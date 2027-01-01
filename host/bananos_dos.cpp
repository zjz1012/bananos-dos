/*
 * bananos-dos — BananaOS (RG DS / RG DS Plus, RK3568) host for DOSBox Pure (libretro core).
 *
 * Hardware contract (docs/EMULATORS.md): two 640x480 or 1024x768 DSI panels on /dev/dri/card0
 * (top = BANANA_TOP, default DSI-2), the bottom panel's touchscreen (sysfs path contains
 * BANANA_TOUCH, default fe5e0000.i2c), the single rocknix-singleadc-joypad evdev device
 * (read, never grabbed), and ALSA "default" at 44.1 kHz S16 stereo.
 *
 * Screen use:
 *   top panel     DOS picture from the core (XRGB8888, aspect-fitted, nearest-neighbour)
 *   bottom panel  two-page virtual DOS keyboard (DOS / F-NAV) + touchpad + mouse buttons
 *
 * Hotkeys (pad, following BananaOS's convention):
 *   F + Start    quit (the core writes its save zip on unload)
 *   F + R / L    save / load state (slot, F+D-pad up/down changes slot)
 *   F + Select   screenshot (BMP in /data/screenshots)
 *   F + B        show / hide the bottom keyboard
 *   F + Y        FPS counter
 *   F + R2       hold to fast-forward
 *
 * Normal pad: handed to the core as a RetroPad (DOSBox Pure maps it per game or with its
 * keyboard preset); the left stick is the left analog stick.
 *
 * The shared display/audio/canvas/evdev code below (DRM/KMS panels, triple-buffered legacy
 * page-flip, ALSA ring, Spleen text, multitouch protocol B) is the same portable host layer
 * first written for the PC-98 app and is kept system-agnostic: only the core, the top
 * picture format and the bottom keyboard pages differ.
 */

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <signal.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <condition_variable>
#include <dlfcn.h>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>

#include "alsa_min.h"
#include "libretro.h"
#include "spleen_ascii_8x16.h"
#include <ft2build.h>
#include FT_FREETYPE_H

namespace fs = std::filesystem;


namespace {

constexpr double kCanvasW = 640.0;
constexpr double kCanvasH = 480.0;

volatile sig_atomic_t g_quit = 0;

void on_signal(int sig)
{
    (void)sig;
    g_quit = 1;
}

double now_sec()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

// A small sysfs/procfs value as text, trailing whitespace trimmed; empty when unreadable.
std::string read_small_file(const char *path)
{
    FILE *f = std::fopen(path, "r");
    if (!f) return {};
    char buf[128] = {0};
    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    size_t end = n;
    while (end && (buf[end - 1] == '\n' || buf[end - 1] == '\r' || buf[end - 1] == ' ')) --end;
    return std::string(buf, end);
}

// ---------------------------------------------------------------- logging

struct Logger {
    FILE *file = nullptr;
    bool verbose = false;

    void open(const std::string &path)
    {
        if (path.empty()) return;
        fs::path p(path);
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
        file = std::fopen(path.c_str(), "a");
    }

    void line(const char *fmt, ...)
    {
        char buf[1024];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        std::fprintf(stderr, "%s\n", buf);
        if (file) {
            std::fprintf(file, "%s\n", buf);
            std::fflush(file);
        }
    }
};

Logger g_log;


// ---------------------------------------------------------------- DRM/KMS

struct KmsPanel {
    uint32_t conn = 0, crtc = 0, w = 0, h = 0;
    drm_mode_modeinfo mode{};
    uint32_t orig_fb = 0;
    uint32_t plane = 0, prop_fb = 0; // primary plane + its FB_ID property (atomic path)
    struct Buf {
        uint32_t handle = 0, fb = 0, pitch = 0;
        uint64_t size = 0;
        uint8_t *map = nullptr;
    } buf[3]; // triple-buffered: one on screen, one flip pending, one being drawn
    int front = 0;
    std::string name;
};

class KmsDisplay {
public:
    ~KmsDisplay() { close(); }

    bool open(std::string &err)
    {
        fd_ = ::open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
        if (fd_ < 0) {
            err = std::string("open /dev/dri/card0: ") + std::strerror(errno);
            return false;
        }
        bool got = false;
        for (int i = 0; i < 100; ++i) {
            if (::ioctl(fd_, DRM_IOCTL_SET_MASTER, 0) == 0) { got = true; break; }
            if (errno == EINVAL) { got = true; break; } // already master
            if (errno != EBUSY && errno != EACCES) break;
            ::usleep(20000);
        }
        if (!got) {
            err = std::string("DRM SET_MASTER: ") + std::strerror(errno);
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        master_ = true;

        drm_mode_card_res res{};
        if (drm_ioctl(DRM_IOCTL_MODE_GETRESOURCES, &res)) { err = "DRM GETRESOURCES"; goto fail; }
        {
            uint32_t conns[16];
            if (res.count_connectors > 16) res.count_connectors = 16;
            res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
            res.count_fbs = res.count_crtcs = res.count_encoders = 0;
            if (drm_ioctl(DRM_IOCTL_MODE_GETRESOURCES, &res)) { err = "DRM GETRESOURCES(2)"; goto fail; }
            if (res.count_connectors > 16) res.count_connectors = 16;

            struct Found { KmsPanel p; };
            std::vector<KmsPanel> found, dsi;
            for (uint32_t i = 0; i < res.count_connectors; ++i) {
                drm_mode_get_connector c{};
                c.connector_id = conns[i];
                if (drm_ioctl(DRM_IOCTL_MODE_GETCONNECTOR, &c)) continue;
                if (c.connection != 1 || !c.encoder_id) continue;
                drm_mode_get_encoder e{};
                e.encoder_id = c.encoder_id;
                if (drm_ioctl(DRM_IOCTL_MODE_GETENCODER, &e) || !e.crtc_id) continue;
                drm_mode_crtc cr{};
                cr.crtc_id = e.crtc_id;
                if (drm_ioctl(DRM_IOCTL_MODE_GETCRTC, &cr) || !cr.mode_valid) continue;
                KmsPanel p;
                p.conn = conns[i];
                p.crtc = e.crtc_id;
                p.mode = cr.mode;
                p.w = cr.mode.hdisplay;
                p.h = cr.mode.vdisplay;
                p.orig_fb = cr.fb_id;
                const char *tn = c.connector_type == DRM_MODE_CONNECTOR_DSI ? "DSI"
                               : c.connector_type == DRM_MODE_CONNECTOR_HDMIA ? "HDMI-A"
                               : c.connector_type == DRM_MODE_CONNECTOR_eDP ? "eDP"
                               : c.connector_type == DRM_MODE_CONNECTOR_VIRTUAL ? "Virtual" : "Conn";
                char nm[32];
                std::snprintf(nm, sizeof(nm), "%s-%u", tn, c.connector_type_id);
                p.name = nm;
                found.push_back(p);
                if (c.connector_type == DRM_MODE_CONNECTOR_DSI) dsi.push_back(p);
            }
            if (dsi.size() == 2) found = dsi;
            if (found.size() != 2) {
                err = "need two connected panels, found " + std::to_string(found.size());
                goto fail;
            }
            const char *want = std::getenv("BANANA_TOP");
            if (!want || !*want) want = "DSI-2";
            int top = -1;
            for (int i = 0; i < 2; ++i)
                if (found[i].name == want) top = i;
            if (top < 0) {
                g_log.line("bananos-dos: top panel '%s' not found (have %s, %s); using first",
                           want, found[0].name.c_str(), found[1].name.c_str());
                top = 0;
            }
            p_[0] = found[top];
            p_[1] = found[top == 0 ? 1 : 0];
        }
        for (int s = 0; s < 2; ++s) {
            KmsPanel &p = p_[s];
            for (int k = 0; k < 3; ++k) {
                drm_mode_create_dumb cd{};
                cd.width = p.w;
                cd.height = p.h;
                cd.bpp = 32;
                if (drm_ioctl(DRM_IOCTL_MODE_CREATE_DUMB, &cd)) { err = "CREATE_DUMB"; goto fail; }
                p.buf[k].handle = cd.handle;
                p.buf[k].pitch = cd.pitch;
                p.buf[k].size = cd.size;
                drm_mode_fb_cmd fb{};
                fb.width = p.w;
                fb.height = p.h;
                fb.pitch = cd.pitch;
                fb.bpp = 32;
                fb.depth = 24;
                fb.handle = cd.handle;
                if (drm_ioctl(DRM_IOCTL_MODE_ADDFB, &fb)) { err = "ADDFB"; goto fail; }
                p.buf[k].fb = fb.fb_id;
                drm_mode_map_dumb md{};
                md.handle = cd.handle;
                if (drm_ioctl(DRM_IOCTL_MODE_MAP_DUMB, &md)) { err = "MAP_DUMB"; goto fail; }
                void *m = ::mmap(nullptr, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, md.offset);
                if (m == MAP_FAILED) { err = "mmap dumb buffer"; goto fail; }
                p.buf[k].map = static_cast<uint8_t *>(m);
                std::memset(p.buf[k].map, 0, cd.size);
            }
            drm_mode_crtc sc{};
            sc.crtc_id = p.crtc;
            sc.fb_id = p.buf[0].fb;
            uint32_t conn = p.conn;
            sc.set_connectors_ptr = (uint64_t)(uintptr_t)&conn;
            sc.count_connectors = 1;
            sc.mode = p.mode;
            sc.mode_valid = 1;
            if (drm_ioctl(DRM_IOCTL_MODE_SETCRTC, &sc)) { err = "SETCRTC: " + std::string(std::strerror(errno)); goto fail; }
            p.front = 0;
        }
        atomic_ = init_atomic();
        g_log.line("bananos-dos: panels %s %ux%u (plane %u), %s %ux%u (plane %u); flips via %s",
                   p_[0].name.c_str(), p_[0].w, p_[0].h, p_[0].plane,
                   p_[1].name.c_str(), p_[1].w, p_[1].h, p_[1].plane,
                   atomic_ ? "atomic" : "legacy page-flip");
        return true;

    fail:
        ::close(fd_);
        fd_ = -1;
        master_ = false;
        return false;
    }

    void close()
    {
        if (fd_ < 0) return;
        wait_flips(120);
        for (int s = 0; s < 2; ++s) {
            KmsPanel &p = p_[s];
            if (p.orig_fb) {
                drm_mode_crtc sc{};
                sc.crtc_id = p.crtc;
                sc.fb_id = p.orig_fb;
                uint32_t conn = p.conn;
                sc.set_connectors_ptr = (uint64_t)(uintptr_t)&conn;
                sc.count_connectors = 1;
                sc.mode = p.mode;
                sc.mode_valid = 1;
                drm_ioctl(DRM_IOCTL_MODE_SETCRTC, &sc);
            }
        }
        if (master_) {
            ::ioctl(fd_, DRM_IOCTL_DROP_MASTER, 0);
            master_ = false;
        }
        for (int s = 0; s < 2; ++s) {
            KmsPanel &p = p_[s];
            for (int k = 0; k < 3; ++k) {
                if (p.buf[k].map) ::munmap(p.buf[k].map, p.buf[k].size);
                if (p.buf[k].fb) { uint32_t id = p.buf[k].fb; drm_ioctl(DRM_IOCTL_MODE_RMFB, &id); }
                if (p.buf[k].handle) {
                    drm_mode_destroy_dumb dd{};
                    dd.handle = p.buf[k].handle;
                    drm_ioctl(DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
                }
                p.buf[k] = {};
            }
        }
        ::close(fd_);
        fd_ = -1;
    }

    int width(int s) const { return (int)p_[s].w; }
    int height(int s) const { return (int)p_[s].h; }
    int back_index(int s) const { return (p_[s].front + 1) % 3; }

    // the hidden scanout buffer of panel s: draw here, then call present()
    uint32_t *back(int s)
    {
        const int b = (p_[s].front + 1) % 3;
        return reinterpret_cast<uint32_t *>(p_[s].buf[b].map);
    }

    // the currently shown buffer (for screenshots)
    const uint32_t *front_pixels(int s) const
    {
        return reinterpret_cast<const uint32_t *>(p_[s].buf[p_[s].front].map);
    }

    void wait_flips(int timeout_ms)
    {
        if (pending_ <= 0) return;
        const int64_t end = (int64_t)(now_sec() * 1000.0) + timeout_ms;
        alignas(8) char ev[1024];
        while (pending_ > 0) {
            int64_t left = end - (int64_t)(now_sec() * 1000.0);
            if (left <= 0) break;
            struct pollfd pf;
            pf.fd = fd_;
            pf.events = POLLIN;
            pf.revents = 0;
            int r = ::poll(&pf, 1, (int)left);
            if (r <= 0) break;
            ssize_t n = ::read(fd_, ev, sizeof(ev));
            if (n <= 0) break;
            ssize_t off = 0;
            while (off + (ssize_t)sizeof(struct drm_event) <= n) {
                struct drm_event *e = reinterpret_cast<struct drm_event *>(ev + off);
                if (e->type == DRM_EVENT_FLIP_COMPLETE && pending_ > 0) --pending_;
                if (e->length == 0) break;
                off += e->length;
            }
        }
        // A flip that never came (asleep, lost master): never hang on it.
        if (pending_ > 0) pending_ = 0;
    }

    // Submit the next frame. With three buffers the picture being drawn never overlaps a
    // buffer that is still on screen or still flipping: the previous flip's completion is
    // waited for here, after drawing, so its vblank latency overlaps the frame's own work
    // instead of stalling the start of the next one.
    // Both panels' primary planes go in one atomic commit when the kernel supports it (one
    // FLIP_COMPLETE event per crtc); otherwise legacy page flip / SETCRTC per crtc.
    void present()
    {
        wait_flips(100);
        if (atomic_ && atomic_flip()) return;
        legacy_present();
    }

private:
    struct ObjProp {
        uint32_t id = 0;
        uint64_t value = 0;
        std::string name;
    };

    bool get_props(uint32_t obj_id, uint32_t obj_type, std::vector<ObjProp> &out)
    {
        drm_mode_obj_get_properties op{};
        op.obj_id = obj_id;
        op.obj_type = obj_type;
        if (drm_ioctl(DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &op)) return false;
        std::vector<uint32_t> ids(op.count_props);
        std::vector<uint64_t> vals(op.count_props); // the kernel writes __u64 prop values
        if (op.count_props) {
            op.props_ptr = (uint64_t)(uintptr_t)ids.data();
            op.prop_values_ptr = (uint64_t)(uintptr_t)vals.data();
            if (drm_ioctl(DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &op)) return false;
        }
        out.clear();
        for (uint32_t i = 0; i < op.count_props; ++i) {
            drm_mode_get_property g{};
            g.prop_id = ids[i];
            if (drm_ioctl(DRM_IOCTL_MODE_GETPROPERTY, &g)) continue;
            ObjProp e;
            e.id = ids[i];
            e.value = vals[i];
            e.name.assign(g.name, ::strnlen(g.name, DRM_PROP_NAME_LEN));
            out.push_back(e);
        }
        return true;
    }

    struct PlaneInfo {
        uint32_t id = 0, possible = 0;
        uint64_t type = ~0ull, crtc_val = 0, fb_val = 0;
        uint32_t prop_fb = 0;
        bool has_type = false;
    };

    bool plane_info(uint32_t id, PlaneInfo &pi)
    {
        pi = PlaneInfo{};
        pi.id = id;
        drm_mode_get_plane gp{};
        gp.plane_id = id;
        if (drm_ioctl(DRM_IOCTL_MODE_GETPLANE, &gp)) return false;
        pi.possible = gp.possible_crtcs;
        std::vector<ObjProp> props;
        if (!get_props(id, DRM_MODE_OBJECT_PLANE, props)) return true; // id/possible still valid
        for (const ObjProp &e : props) {
            if (e.name == "type") { pi.type = e.value; pi.has_type = true; }
            else if (e.name == "CRTC_ID") pi.crtc_val = e.value;
            else if (e.name == "FB_ID") { pi.fb_val = e.value; pi.prop_fb = e.id; }
        }
        return true;
    }

    bool init_atomic()
    {
        drm_mode_get_plane_res pr{};
        if (drm_ioctl(DRM_IOCTL_MODE_GETPLANERESOURCES, &pr)) return false;
        const uint32_t np = std::min<uint32_t>(pr.count_planes, 64);
        if (!np) return false;
        uint32_t planes[64] = {0};
        pr.count_planes = np;
        pr.plane_id_ptr = (uint64_t)(uintptr_t)planes;
        if (drm_ioctl(DRM_IOCTL_MODE_GETPLANERESOURCES, &pr)) return false;

        // possible_crtcs is a bitmask over the crtc ids GETRESOURCES lists.
        uint32_t crtc_ids[32] = {0};
        uint32_t nc = 0;
        {
            drm_mode_card_res res{};
            if (drm_ioctl(DRM_IOCTL_MODE_GETRESOURCES, &res)) return false;
            nc = std::min<uint32_t>(res.count_crtcs, 32);
            if (nc) {
                res.count_crtcs = nc;
                res.crtc_id_ptr = (uint64_t)(uintptr_t)crtc_ids;
                if (drm_ioctl(DRM_IOCTL_MODE_GETRESOURCES, &res)) nc = 0;
            }
        }

        // GETPLANE's own crtc_id field came back 0 for every plane on this kernel, so the
        // binding is read from the atomic properties instead: CRTC_ID / FB_ID / type.
        std::vector<PlaneInfo> infos;
        std::string table;
        for (uint32_t i = 0; i < np; ++i) {
            PlaneInfo pi;
            if (!plane_info(planes[i], pi)) continue;
            infos.push_back(pi);
            char buf[128];
            std::snprintf(buf, sizeof(buf), " %u:type=%s crtc=%llu fb=%llu poss=0x%x", pi.id,
                          pi.has_type ? std::to_string((unsigned long long)pi.type).c_str() : "?",
                          (unsigned long long)pi.crtc_val, (unsigned long long)pi.fb_val, pi.possible);
            table += buf;
        }
        g_log.line("bananos-dos: planes:%s", table.c_str());

        // For each panel pick the primary plane (type 1) that scans it out: the one whose
        // CRTC_ID / FB_ID properties name the crtc / framebuffer SETCRTC just put there,
        // with possible_crtcs covering the crtc as a tie-breaker.
        std::vector<bool> used(infos.size(), false);
        for (int s = 0; s < 2; ++s) {
            KmsPanel &p = p_[s];
            int crtc_bit = -1;
            for (uint32_t k = 0; k < nc; ++k)
                if (crtc_ids[k] == p.crtc) crtc_bit = (int)k;
            int best = -1, best_score = -1;
            for (size_t i = 0; i < infos.size(); ++i) {
                const PlaneInfo &pi = infos[i];
                if (used[i]) continue;
                if (pi.has_type && pi.type != 1) continue; // DRM_PLANE_TYPE_PRIMARY
                if (!pi.prop_fb) continue;
                int score = 0;
                if (pi.crtc_val == p.crtc) score += 4;
                if (pi.fb_val && pi.fb_val == p.buf[0].fb) score += 2;
                if (crtc_bit >= 0 && (pi.possible & (1u << crtc_bit))) score += 1;
                if (score > best_score) { best_score = score; best = (int)i; }
            }
            if (best < 0 || best_score == 0) {
                // No positive match: only take an unmatched primary if it is the only one left.
                int primaries_left = 0;
                for (size_t i = 0; i < infos.size(); ++i)
                    if (!used[i] && infos[i].prop_fb && (!infos[i].has_type || infos[i].type == 1))
                        ++primaries_left;
                if (best < 0 || primaries_left > 1) {
                    g_log.line("bananos-dos: %s: no primary plane for crtc %u", p.name.c_str(), p.crtc);
                    return false;
                }
            }
            used[best] = true;
            p.plane = infos[best].id;
            p.prop_fb = infos[best].prop_fb;
            g_log.line("bananos-dos: %s: crtc %u -> primary plane %u (score %d)", p.name.c_str(), p.crtc,
                       p.plane, best_score);
        }
        return true;
    }

    bool atomic_flip()
    {
        const int b0 = (p_[0].front + 1) % 3, b1 = (p_[1].front + 1) % 3;
        uint32_t objs[2] = {p_[0].plane, p_[1].plane};
        uint32_t cnts[2] = {1, 1};
        uint32_t props[2] = {p_[0].prop_fb, p_[1].prop_fb};
        uint64_t vals[2] = {p_[0].buf[b0].fb, p_[1].buf[b1].fb};
        drm_mode_atomic at{};
        at.flags = DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT;
        at.count_objs = 2;
        at.objs_ptr = (uint64_t)(uintptr_t)objs;
        at.count_props_ptr = (uint64_t)(uintptr_t)cnts;
        at.props_ptr = (uint64_t)(uintptr_t)props;
        at.prop_values_ptr = (uint64_t)(uintptr_t)vals;
        at.user_data = ++flip_seq_;
        const int r = drm_ioctl(DRM_IOCTL_MODE_ATOMIC, &at);
        if (r == 0) {
            pending_ += 2; // one FLIP_COMPLETE event per crtc in the commit
            p_[0].front = b0;
            p_[1].front = b1;
            return true;
        }
        if (!atomic_fail_logged_) {
            atomic_fail_logged_ = true;
            g_log.line("bananos-dos: atomic flip: %s; falling back to legacy page flip", std::strerror(errno));
        }
        return false;
    }

    void legacy_present()
    {
        for (int s = 0; s < 2; ++s) {
            KmsPanel &p = p_[s];
            const int b = (p.front + 1) % 3;
            drm_mode_crtc_page_flip pf{};
            pf.crtc_id = p.crtc;
            pf.fb_id = p.buf[b].fb;
            pf.flags = DRM_MODE_PAGE_FLIP_EVENT;
            if (drm_ioctl(DRM_IOCTL_MODE_PAGE_FLIP, &pf) == 0) {
                ++pending_;
                p.front = b;
            } else {
                if (!flip_logged_) {
                    flip_logged_ = true;
                    g_log.line("bananos-dos: page flip on %s: %s; falling back to SETCRTC", p.name.c_str(),
                               std::strerror(errno));
                }
                drm_mode_crtc sc{};
                sc.crtc_id = p.crtc;
                sc.fb_id = p.buf[b].fb;
                uint32_t conn = p.conn;
                sc.set_connectors_ptr = (uint64_t)(uintptr_t)&conn;
                sc.count_connectors = 1;
                sc.mode = p.mode;
                sc.mode_valid = 1;
                if (drm_ioctl(DRM_IOCTL_MODE_SETCRTC, &sc) == 0) {
                    p.front = b;
                } else if (!setcrtc_logged_) {
                    setcrtc_logged_ = true;
                    g_log.line("bananos-dos: SETCRTC on %s: %s", p.name.c_str(), std::strerror(errno));
                }
            }
        }
    }

    // (wait_flips, drm_ioctl and the fields live below)
public:
private:
    int drm_ioctl(unsigned long req, void *arg)
    {
        int r;
        do {
            r = ::ioctl(fd_, req, arg);
        } while (r == -1 && (errno == EINTR || errno == EAGAIN));
        return r;
    }

    int fd_ = -1;
    bool master_ = false;
    bool atomic_ = false;
    bool atomic_fail_logged_ = false;
    bool flip_logged_ = false;
    bool setcrtc_logged_ = false;
    uint64_t flip_seq_ = 0;
    int pending_ = 0;
    KmsPanel p_[2];
};


// ---------------------------------------------------------------- ALSA output

class AlsaOut {
public:
    ~AlsaOut() { close(); }

    bool is_open() const { return pcm_ != nullptr; }

    // "default" is exclusive on these boards: -EBUSY means another process (an emulator the menu
    // just closed, an app still holding it, a music app) still holds the card. Retry a few times
    // instead of running the whole session silent.
    bool open(std::string &err, int tries = 1, int gap_ms = 100)
    {
        int r = -EBUSY;
        for (int i = 0; i < tries; ++i) {
            pcm_ = nullptr;
            r = snd_pcm_open(&pcm_, "default", SND_PCM_STREAM_PLAYBACK, 0);
            if (r >= 0) break;
            if (r != -EBUSY && r != -EAGAIN) break;
            if (i + 1 < tries) ::usleep((useconds_t)gap_ms * 1000);
        }
        if (r < 0) {
            err = std::string("snd_pcm_open: ") + snd_strerror(r);
            if (r == -EBUSY) {
                // Say whether the card is actually streaming (someone playing) right now.
                for (const char *st : {"/proc/asound/card0/pcm0p/sub0/status",
                                       "/proc/asound/card1/pcm0p/sub0/status"}) {
                    if (FILE *f = std::fopen(st, "r")) {
                        char line[96] = {0};
                        if (std::fgets(line, sizeof(line), f)) {
                            std::string l(line);
                            while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
                            if (!l.empty()) { err += " (" + l + ")"; break; }
                        }
                        std::fclose(f);
                    }
                }
            }
            pcm_ = nullptr;
            return false;
        }
        r = snd_pcm_set_params(pcm_, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 44100, 1, 60000);
        if (r < 0) {
            err = std::string("snd_pcm_set_params: ") + snd_strerror(r);
            snd_pcm_close(pcm_);
            pcm_ = nullptr;
            return false;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (ring_.size() != kRingFrames * 2) ring_.assign(kRingFrames * 2, 0);
            r_ = w_ = count_ = 0;
            quit_ = false;
        }
        th_ = std::thread([this] { run(); });
        return true;
    }

    // Called from the frame loop: queues the samples and returns at once. The blocking
    // snd_pcm_writei() happens on the writer thread, so a full sound card buffer no longer
    // eats 2-5 ms out of the 17.7 ms one frame has.
    void write(const int16_t *data, size_t frames)
    {
        if (!pcm_) return;
        if (frames > kRingFrames) frames = kRingFrames;
        {
            std::lock_guard<std::mutex> lk(mu_);
            const size_t room = kRingFrames - count_;
            if (frames > room) {
                // The writer fell behind by the whole ring: keep the older queued sound (it
                // matches what is on screen) and drop the newest frames.
                dropped_ += frames - room;
                frames = room;
            }
            const size_t first = std::min(frames, kRingFrames - w_);
            std::memcpy(ring_.data() + w_ * 2, data, first * 2 * sizeof(int16_t));
            if (frames > first)
                std::memcpy(ring_.data(), data + first * 2, (frames - first) * 2 * sizeof(int16_t));
            w_ = (w_ + frames) % kRingFrames;
            count_ += frames;
        }
        cv_.notify_one();
    }

    uint64_t dropped() const { return dropped_; }

    void close()
    {
        if (!pcm_) return;
        {
            std::lock_guard<std::mutex> lk(mu_);
            quit_ = true;
        }
        cv_.notify_all();
        if (th_.joinable()) th_.join();
        snd_pcm_close(pcm_);
        pcm_ = nullptr;
    }

private:
    static constexpr size_t kRingFrames = 44100; // one second of stereo S16

    void run()
    {
        std::vector<int16_t> chunk;
        for (;;) {
            size_t n = 0;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this] { return quit_ || count_ > 0; });
                if (quit_) break;
                n = std::min<size_t>(count_, 4096);
                chunk.resize(n * 2);
                const size_t first = std::min(n, kRingFrames - r_);
                std::memcpy(chunk.data(), ring_.data() + r_ * 2, first * 2 * sizeof(int16_t));
                if (n > first)
                    std::memcpy(chunk.data() + first * 2, ring_.data(), (n - first) * 2 * sizeof(int16_t));
                r_ = (r_ + n) % kRingFrames;
                count_ -= n;
            }
            const int16_t *data = chunk.data();
            size_t frames = n;
            while (frames > 0) {
                snd_pcm_sframes_t w = snd_pcm_writei(pcm_, data, (snd_pcm_uframes_t)frames);
                if (w < 0) {
                    if (snd_pcm_recover(pcm_, (int)w, 1) < 0) break;
                    continue;
                }
                if (w == 0) break;
                data += (size_t)w * 2;
                frames -= (size_t)w;
            }
        }
    }

    snd_pcm_t *pcm_ = nullptr;
    std::thread th_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::vector<int16_t> ring_;
    size_t r_ = 0, w_ = 0, count_ = 0;
    bool quit_ = false;
    uint64_t dropped_ = 0;
};


// ---------------------------------------------------------------- drawing

struct Canvas {
    uint32_t *px = nullptr;
    int w = 0, h = 0;
    double s = 1.0; // physical pixels per logical (640x480) pixel
};

void fill_phys(Canvas &c, int x0, int y0, int x1, int y1, uint32_t color)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > c.w) x1 = c.w;
    if (y1 > c.h) y1 = c.h;
    if (x1 <= x0 || y1 <= y0) return;
    for (int y = y0; y < y1; ++y) {
        uint32_t *row = c.px + (size_t)y * c.w + x0;
        for (int x = x0; x < x1; ++x) row[x - x0] = color;
    }
}

void fill_rect(Canvas &c, double lx, double ly, double lw, double lh, uint32_t color)
{
    fill_phys(c, (int)std::lround(lx * c.s), (int)std::lround(ly * c.s),
              (int)std::lround((lx + lw) * c.s), (int)std::lround((ly + lh) * c.s), color);
}

void stroke_rect(Canvas &c, double lx, double ly, double lw, double lh, double t, uint32_t color)
{
    fill_rect(c, lx, ly, lw, t, color);
    fill_rect(c, lx, ly + lh - t, lw, t, color);
    fill_rect(c, lx, ly, t, lh, color);
    fill_rect(c, lx + lw - t, ly, t, lh, color);
}

void draw_text(Canvas &c, double lx, double ly, const char *text, uint32_t color, double scale = 1.0)
{
    const double u = scale * c.s;
    const int base_x = (int)std::lround(lx * c.s);
    const int base_y = (int)std::lround(ly * c.s);
    int pen = base_x;
    for (const char *p = text; *p; ++p) {
        unsigned char ch = (unsigned char)*p;
        if (ch < 0x20 || ch > 0x7e) ch = '?';
        const unsigned char *glyph = spleen_ascii_8x16[ch - 0x20];
        for (int row = 0; row < 16; ++row) {
            const unsigned bits = glyph[row];
            if (!bits) continue;
            const int y0 = base_y + (int)std::lround(row * u);
            const int y1 = base_y + (int)std::lround((row + 1) * u);
            for (int col = 0; col < 8; ++col) {
                if (bits & (0x80 >> col)) {
                    const int x0 = pen + (int)std::lround(col * u);
                    const int x1 = pen + (int)std::lround((col + 1) * u);
                    fill_phys(c, x0, y0, x1, y1, color);
                }
            }
        }
        pen += (int)std::lround(8.0 * u);
    }
}

int text_width_logical(const char *text, double scale = 1.0)
{
    return (int)std::lround(std::strlen(text) * 8.0 * scale);
}

// np2's frame (RGB565, fh rows of 640 pixels), aspect-fitted into the canvas nearest-neighbour
// and written as XRGB8888. Each source row is converted and expanded to the panel width once,
// then copied (memcpy) to every destination row that shows it; only the picture area is
// touched: the bars stay black from open until a size change clears them.
void draw_frame_rgb565(Canvas &c, const uint16_t *pix, int fw, int fh)
{
    struct Fit { const uint32_t *px; int x0, y0, dw, dh; };
    static Fit fits[4] = {};
    Fit *fit = nullptr;
    for (Fit &f : fits) if (f.px == c.px) { fit = &f; break; }
    if (!fit) for (Fit &f : fits) if (!f.px) { fit = &f; break; }
    if (!fit) fit = &fits[0];

    if (!pix || fw <= 0 || fh <= 0 || fw > 640) {
        fill_phys(c, 0, 0, c.w, c.h, 0);
        *fit = Fit{c.px, 0, 0, c.w, c.h};
        return;
    }
    const double sc = std::min((double)c.w / fw, (double)c.h / fh);
    const int dw = std::max(1, (int)std::lround(fw * sc));
    const int dh = std::max(1, (int)std::lround(fh * sc));
    const int x0 = (c.w - dw) / 2;
    const int y0 = (c.h - dh) / 2;
    if (fit->px != c.px || fit->x0 != x0 || fit->y0 != y0 || fit->dw != dw || fit->dh != dh) {
        fill_phys(c, 0, 0, c.w, c.h, 0);
        *fit = Fit{c.px, x0, y0, dw, dh};
    }
    static std::vector<int> cols;
    static std::vector<uint32_t> conv, out;
    if ((int)cols.size() < dw) cols.resize(dw);
    for (int x = 0; x < dw; ++x) {
        int sx = (int)(((int64_t)x * fw) / dw);
        if (sx >= fw) sx = fw - 1;
        cols[x] = sx;
    }
    if ((int)conv.size() < fw) conv.resize(fw);
    if ((int)out.size() < dw) out.resize(dw);

    int y = 0;
    while (y < dh) {
        int sy = (int)(((int64_t)y * fh) / dh);
        if (sy >= fh) sy = fh - 1;
        int y_end = y + 1;
        while (y_end < dh && (int)(((int64_t)y_end * fh) / dh) == sy) ++y_end;
        const uint16_t *src = pix + (size_t)sy * 640;
        for (int x = 0; x < fw; ++x) {
            const uint32_t p = src[x];
            const uint32_t r = (p >> 11) & 0x1f, g = (p >> 5) & 0x3f, b = p & 0x1f;
            conv[x] = (((r << 3) | (r >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2));
        }
        for (int x = 0; x < dw; ++x) out[x] = conv[cols[x]];
        for (int yy = y; yy < y_end; ++yy)
            std::memcpy(c.px + (size_t)(y0 + yy) * c.w + x0, out.data(), (size_t)dw * 4);
        y = y_end;
    }
}


// ---------------------------------------------------------------- evdev input

int evdev_open(const std::string &path)
{
    return ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
}

class InputDev {
public:
    int pad_fd = -1, touch_fd = -1;
    bool touch_is_mt = false;
    int tminx = 0, tmaxx = 639, tminy = 0, tmaxy = 479;
    bool stick_ok = false;
    int sx_min = 0, sx_max = 0, sy_min = 0, sy_max = 0;
    double stick_x = 0, stick_y = 0;

    ~InputDev()
    {
        if (pad_fd >= 0) ::close(pad_fd);
        if (touch_fd >= 0) ::close(touch_fd);
    }

    bool open_pad(std::string &err)
    {
        int fallback = -1;
        for (int i = 0; i < 32; ++i) {
            char path[64];
            std::snprintf(path, sizeof(path), "/dev/input/event%d", i);
            int fd = evdev_open(path);
            if (fd < 0) continue;
            char name[256] = {0};
            ::ioctl(fd, EVIOCGNAME(sizeof(name)), name);
            if (std::strstr(name, "rocknix-singleadc-joypad")) {
                if (fallback >= 0) ::close(fallback);
                pad_fd = fd;
                break;
            }
            if (fallback < 0) {
                unsigned long keybits[(KEY_MAX / 8 / sizeof(long)) + 2] = {0};
                if (::ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) >= 0) {
                    auto has = [&](int code) { return (keybits[code / (8 * sizeof(long))] >> (code % (8 * sizeof(long)))) & 1UL; };
                    if (has(BTN_SOUTH) && has(BTN_EAST) && has(BTN_START)) fallback = fd;
                    else ::close(fd);
                } else {
                    ::close(fd);
                }
            } else {
                ::close(fd);
            }
        }
        if (pad_fd < 0) pad_fd = fallback;
        if (pad_fd < 0) { err = "no gamepad evdev device"; return false; }
        struct input_absinfo ai{};
        if (::ioctl(pad_fd, EVIOCGABS(ABS_X), &ai) == 0 && ai.maximum > ai.minimum &&
            ::ioctl(pad_fd, EVIOCGABS(ABS_Y), &ai) == 0) {
            struct input_absinfo ax{}, ay{};
            ::ioctl(pad_fd, EVIOCGABS(ABS_X), &ax);
            ::ioctl(pad_fd, EVIOCGABS(ABS_Y), &ay);
            if (ax.maximum > ax.minimum && ay.maximum > ay.minimum) {
                sx_min = ax.minimum; sx_max = ax.maximum;
                sy_min = ay.minimum; sy_max = ay.maximum;
                stick_ok = true;
            }
        }
        return true;
    }

    bool open_touch(std::string &err)
    {
        const char *want = std::getenv("BANANA_TOUCH");
        if (!want || !*want) want = "fe5e0000.i2c";
        int fallback = -1;
        for (int i = 0; i < 32; ++i) {
            char path[64];
            std::snprintf(path, sizeof(path), "/dev/input/event%d", i);
            int fd = evdev_open(path);
            if (fd < 0) continue;
            char syspath[256];
            std::snprintf(syspath, sizeof(syspath), "/sys/class/input/event%d", i);
            char real[512];
            ssize_t n = ::readlink(syspath, real, sizeof(real) - 1);
            if (n > 0) {
                real[n] = 0;
                if (std::strstr(real, want)) {
                    if (fallback >= 0) ::close(fallback);
                    touch_fd = fd;
                    break;
                }
            }
            if (fallback < 0) {
                unsigned long absbits[(ABS_MAX / 8 / sizeof(long)) + 2] = {0};
                if (::ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) >= 0) {
                    auto has = [&](int code) { return (absbits[code / (8 * sizeof(long))] >> (code % (8 * sizeof(long)))) & 1UL; };
                    if (has(ABS_MT_POSITION_X) && has(ABS_MT_POSITION_Y)) fallback = fd;
                    else ::close(fd);
                } else {
                    ::close(fd);
                }
            } else {
                ::close(fd);
            }
        }
        if (touch_fd < 0) touch_fd = fallback;
        if (touch_fd < 0) { err = "no touchscreen evdev device"; return false; }

        unsigned long absbits[(ABS_MAX / 8 / sizeof(long)) + 2] = {0};
        ::ioctl(touch_fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits);
        auto has = [&](int code) { return (absbits[code / (8 * sizeof(long))] >> (code % (8 * sizeof(long)))) & 1UL; };
        touch_is_mt = has(ABS_MT_POSITION_X) && has(ABS_MT_POSITION_Y) && has(ABS_MT_TRACKING_ID);

        struct input_absinfo ax{}, ay{};
        if (touch_is_mt) {
            ::ioctl(touch_fd, EVIOCGABS(ABS_MT_POSITION_X), &ax);
            ::ioctl(touch_fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay);
        } else {
            ::ioctl(touch_fd, EVIOCGABS(ABS_X), &ax);
            ::ioctl(touch_fd, EVIOCGABS(ABS_Y), &ay);
        }
        tminx = ax.minimum; tmaxx = ax.maximum;
        tminy = ay.minimum; tmaxy = ay.maximum;
        if (tmaxx <= tminx) { tminx = 0; tmaxx = 639; }
        if (tmaxy <= tminy) { tminy = 0; tmaxy = 479; }
        g_log.line("bananos-dos: touch %s %s x[%d..%d] y[%d..%d]", touch_is_mt ? "MT" : "single", want,
                   tminx, tmaxx, tminy, tmaxy);
        return true;
    }

    template <class T>
    void process_pad(T &app)
    {
        if (pad_fd < 0) return;
        struct input_event ev;
        while (::read(pad_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_KEY) {
                app.pad_key(ev.code, ev.value != 0);
            } else if (ev.type == EV_ABS) {
                if (ev.code == ABS_X && stick_ok)
                    stick_x = std::clamp(((double)ev.value - (sx_min + sx_max) / 2.0) / ((sx_max - sx_min) / 2.0), -1.0, 1.0);
                else if (ev.code == ABS_Y && stick_ok)
                    stick_y = std::clamp(((double)ev.value - (sy_min + sy_max) / 2.0) / ((sy_max - sy_min) / 2.0), -1.0, 1.0);
            }
        }
        app.apply_stick(stick_x, stick_y);
    }

    template <class T>
    void process_touch(T &app)
    {
        if (touch_fd < 0) return;
        struct input_event ev;
        if (touch_is_mt) {
            while (::read(touch_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_ABS) {
                    switch (ev.code) {
                    case ABS_MT_SLOT:
                        if (ev.value >= 0 && ev.value < 10) cur_slot_ = ev.value;
                        break;
                    case ABS_MT_POSITION_X:
                        mt_[cur_slot_].rx = ev.value;
                        mt_[cur_slot_].moved = true;
                        break;
                    case ABS_MT_POSITION_Y:
                        mt_[cur_slot_].ry = ev.value;
                        mt_[cur_slot_].moved = true;
                        break;
                    case ABS_MT_TRACKING_ID:
                        if (ev.value >= 0) {
                            mt_[cur_slot_].down_pending = true;
                            mt_[cur_slot_].up_pending = false;
                            mt_[cur_slot_].moved = true;
                        } else {
                            mt_[cur_slot_].up_pending = true;
                            mt_[cur_slot_].down_pending = false;
                        }
                        break;
                    default: break;
                    }
                } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                    for (int i = 0; i < 10; ++i) {
                        if (mt_[i].up_pending) {
                            mt_[i].up_pending = false;
                            if (mt_[i].active) { mt_[i].active = false; app.touch_up(i); }
                            mt_[i].moved = false;
                        }
                    }
                    for (int i = 0; i < 10; ++i) {
                        if (mt_[i].down_pending) {
                            mt_[i].down_pending = false;
                            mt_[i].active = true;
                            mt_[i].moved = false;
                            app.touch_down(i, to_lx(mt_[i].rx), to_ly(mt_[i].ry));
                        } else if (mt_[i].active && mt_[i].moved) {
                            app.touch_move(i, to_lx(mt_[i].rx), to_ly(mt_[i].ry));
                        }
                        mt_[i].moved = false;
                    }
                }
            }
        } else {
            while (::read(touch_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_ABS) {
                    if (ev.code == ABS_X) { single_x_ = ev.value; single_moved_ = true; }
                    else if (ev.code == ABS_Y) { single_y_ = ev.value; single_moved_ = true; }
                } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                    single_btn_ = ev.value != 0;
                    single_pending_ = true;
                } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                    if (single_btn_) {
                        if (!single_active_) {
                            single_active_ = true;
                            app.touch_down(0, to_lx(single_x_), to_ly(single_y_));
                        } else if (single_moved_) {
                            app.touch_move(0, to_lx(single_x_), to_ly(single_y_));
                        }
                    } else if (single_active_ || single_pending_) {
                        single_active_ = false;
                        app.touch_up(0);
                    }
                    single_pending_ = false;
                    single_moved_ = false;
                }
            }
        }
    }

private:
    struct MtSlot {
        bool active = false, down_pending = false, up_pending = false, moved = false;
        int rx = 0, ry = 0;
    };
    MtSlot mt_[10];
    int cur_slot_ = 0;
    int single_x_ = 0, single_y_ = 0;
    bool single_btn_ = false, single_pending_ = false, single_active_ = false, single_moved_ = false;

    double to_lx(int raw) const
    {
        double v = (double)(raw - tminx) / (double)(tmaxx - tminx) * kCanvasW;
        return std::clamp(v, 0.0, kCanvasW - 0.001);
    }
    double to_ly(int raw) const
    {
        double v = (double)(raw - tminy) / (double)(tmaxy - tminy) * kCanvasH;
        return std::clamp(v, 0.0, kCanvasH - 0.001);
    }
};


// ---------------------------------------------------------------- libretro core

struct CoreLib {
    void *handle = nullptr;
    void (*init)(void) = nullptr;
    void (*deinit)(void) = nullptr;
    void (*set_environment)(retro_environment_t) = nullptr;
    void (*set_video_refresh)(retro_video_refresh_t) = nullptr;
    void (*set_audio_sample)(retro_audio_sample_t) = nullptr;
    void (*set_audio_sample_batch)(retro_audio_sample_batch_t) = nullptr;
    void (*set_input_poll)(retro_input_poll_t) = nullptr;
    void (*set_input_state)(retro_input_state_t) = nullptr;
    void (*get_system_info)(struct retro_system_info *) = nullptr;
    void (*get_system_av_info)(struct retro_system_av_info *) = nullptr;
    bool (*load_game)(const struct retro_game_info *) = nullptr;
    void (*unload_game)(void) = nullptr;
    void (*run)(void) = nullptr;
    void (*reset)(void) = nullptr;
    void (*set_controller_port_device)(unsigned, unsigned) = nullptr;
    size_t (*serialize_size)(void) = nullptr;
    bool (*serialize)(void *, size_t) = nullptr;
    bool (*unserialize)(const void *, size_t) = nullptr;
    unsigned (*api_version)(void) = nullptr;

    template <class T>
    static bool get(void *h, T &fn, const char *name)
    {
        fn = reinterpret_cast<T>(::dlsym(h, name));
        return fn != nullptr;
    }

    bool load(const std::string &path, std::string &err)
    {
        handle = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!handle) {
            const char *e = ::dlerror();
            err = e ? e : "dlopen failed";
            return false;
        }
        const bool ok = get(handle, api_version, "retro_api_version") &&
                        get(handle, init, "retro_init") && get(handle, deinit, "retro_deinit") &&
                        get(handle, set_environment, "retro_set_environment") &&
                        get(handle, set_video_refresh, "retro_set_video_refresh") &&
                        get(handle, set_audio_sample, "retro_set_audio_sample") &&
                        get(handle, set_audio_sample_batch, "retro_set_audio_sample_batch") &&
                        get(handle, set_input_poll, "retro_set_input_poll") &&
                        get(handle, set_input_state, "retro_set_input_state") &&
                        get(handle, get_system_info, "retro_get_system_info") &&
                        get(handle, get_system_av_info, "retro_get_system_av_info") &&
                        get(handle, load_game, "retro_load_game") &&
                        get(handle, unload_game, "retro_unload_game") &&
                        get(handle, run, "retro_run") && get(handle, reset, "retro_reset") &&
                        get(handle, set_controller_port_device, "retro_set_controller_port_device") &&
                        get(handle, serialize_size, "retro_serialize_size") &&
                        get(handle, serialize, "retro_serialize") &&
                        get(handle, unserialize, "retro_unserialize");
        if (!ok) {
            err = "not a libretro core: " + path;
            ::dlclose(handle);
            handle = nullptr;
            return false;
        }
        return true;
    }

    void close()
    {
        if (handle) {
            ::dlclose(handle);
            handle = nullptr;
        }
    }
};

// Everything the libretro callbacks read or write. The core calls back into these from the
// same thread as retro_run(), except the keyboard callback, which the host itself invokes.
struct FrontendState {
    std::string system_dir, save_dir, core_assets, content_dir;
    std::map<std::string, std::string> vars;
    bool pixfmt_ok = false;
    double fps = 0.0; // pacing rate; the core updates it through SET_SYSTEM_AV_INFO
    std::vector<uint32_t> frame;
    int fw = 0, fh = 0;
    uint64_t frame_seq = 0;
    AlsaOut *audio = nullptr;
    bool audio_enabled = false;
    uint64_t audio_frames = 0;
    bool pad[16] = {false};
    int16_t ax = 0, ay = 0;
    int mouse_dx = 0, mouse_dy = 0;
    bool mouse_l = false, mouse_r = false;
    int pointer_x = 0, pointer_y = 0;
    bool pointer_down = false;
    std::set<unsigned> keys;
    retro_keyboard_event_t kbd_cb = nullptr;
    bool fast_forward = false;
};

FrontendState g_fe;

retro_time_t RETRO_CALLCONV perf_time_usec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (retro_time_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

void RETRO_CALLCONV core_log(enum retro_log_level level, const char *fmt, ...)
{
    if (level == RETRO_LOG_DEBUG) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    size_t n = std::strlen(buf);
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
    if (n) g_log.line("bananos-dos: core: %s", buf);
}

bool RETRO_CALLCONV core_environment(unsigned cmd, void *data)
{
    switch (cmd) {
    case RETRO_ENVIRONMENT_GET_LOG_INTERFACE: {
        struct retro_log_callback *cb = static_cast<struct retro_log_callback *>(data);
        cb->log = core_log;
        return true;
    }
    case RETRO_ENVIRONMENT_GET_CAN_DUPE:
        if (data) *static_cast<bool *>(data) = true;
        return true;
    case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: {
        const enum retro_pixel_format fmt = *static_cast<const enum retro_pixel_format *>(data);
        g_fe.pixfmt_ok = (fmt == RETRO_PIXEL_FORMAT_XRGB8888);
        return g_fe.pixfmt_ok;
    }
    case RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK:
        g_fe.kbd_cb = static_cast<const struct retro_keyboard_callback *>(data)->callback;
        return true;
    case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
        *static_cast<const char **>(data) = g_fe.system_dir.c_str();
        return true;
    case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
        *static_cast<const char **>(data) = g_fe.save_dir.c_str();
        return true;
    case RETRO_ENVIRONMENT_GET_CORE_ASSETS_DIRECTORY:
        *static_cast<const char **>(data) = g_fe.core_assets.c_str();
        return true;
    case RETRO_ENVIRONMENT_GET_VARIABLE: {
        struct retro_variable *v = static_cast<struct retro_variable *>(data);
        const auto it = g_fe.vars.find(v->key ? v->key : "");
        if (it == g_fe.vars.end()) {
            v->value = nullptr;
            return false;
        }
        v->value = it->second.c_str();
        return true;
    }
    case RETRO_ENVIRONMENT_SET_VARIABLES:
        return true;
    case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
        if (data) *static_cast<bool *>(data) = false;
        return true;
    case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
        return false; // stay on the legacy SET_VARIABLES path
    case RETRO_ENVIRONMENT_SET_SUPPORT_ACHIEVEMENTS:
        return true;
    case RETRO_ENVIRONMENT_GET_PERF_INTERFACE: {
        struct retro_perf_callback *p = static_cast<struct retro_perf_callback *>(data);
        std::memset(p, 0, sizeof(*p));
        p->get_time_usec = perf_time_usec;
        return true;
    }
    case RETRO_ENVIRONMENT_GET_FASTFORWARDING:
        if (data) *static_cast<bool *>(data) = g_fe.fast_forward;
        return true;
    case RETRO_ENVIRONMENT_SET_MESSAGE: {
        const struct retro_message *m = static_cast<const struct retro_message *>(data);
        if (m && m->msg) g_log.line("bananos-dos: core message: %s", m->msg);
        return true;
    }
    case RETRO_ENVIRONMENT_SET_MESSAGE_EXT: {
        const struct retro_message_ext *m = static_cast<const struct retro_message_ext *>(data);
        if (m && m->msg) g_log.line("bananos-dos: core message: %s", m->msg);
        return true;
    }
    case RETRO_ENVIRONMENT_GET_LANGUAGE:
        if (data) *static_cast<unsigned *>(data) = RETRO_LANGUAGE_ENGLISH;
        return true;
    case RETRO_ENVIRONMENT_SET_GEOMETRY:
        return true;
    case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO: {
        // DOSBox Pure changes the frame rate with the emulated video mode (70.09 Hz text
        // and VGA 400-line modes, 60 Hz 480-line modes, ...); follow it so pacing stays right.
        const struct retro_system_av_info *av = static_cast<const struct retro_system_av_info *>(data);
        if (av && av->timing.fps > 1.0 && av->timing.fps != g_fe.fps) {
            g_fe.fps = av->timing.fps;
            g_log.line("bananos-dos: core sets %ux%u @ %.2f Hz", av->geometry.base_width, av->geometry.base_height,
                       av->timing.fps);
        }
        return true;
    }
    case RETRO_ENVIRONMENT_SHUTDOWN:
        g_log.line("bananos-dos: core asked to shut down");
        g_quit = true;
        return true;
    default:
        return false;
    }
}

void RETRO_CALLCONV core_video(const void *data, unsigned width, unsigned height, size_t pitch)
{
    if (!data) return; // unchanged since the last frame
    if (width == 0 || height == 0 || width > 4096 || height > 4096) return;
    if (pitch < (size_t)width * 4) return;
    g_fe.frame.resize((size_t)width * height);
    const uint8_t *src = static_cast<const uint8_t *>(data);
    for (unsigned y = 0; y < height; ++y)
        std::memcpy(g_fe.frame.data() + (size_t)y * width, src + (size_t)y * pitch, (size_t)width * 4);
    g_fe.fw = (int)width;
    g_fe.fh = (int)height;
    ++g_fe.frame_seq;
}

size_t RETRO_CALLCONV core_audio_batch(const int16_t *data, size_t frames)
{
    if (!data || !frames) return frames;
    g_fe.audio_frames += frames;
    if (g_fe.audio && g_fe.audio_enabled) g_fe.audio->write(data, frames);
    return frames;
}

void RETRO_CALLCONV core_audio_sample(int16_t left, int16_t right)
{
    const int16_t buf[2] = {left, right};
    core_audio_batch(buf, 1);
}

void RETRO_CALLCONV core_input_poll(void) {}

int16_t RETRO_CALLCONV core_input_state(unsigned port, unsigned device, unsigned index, unsigned id)
{
    if (port != 0) return 0;
    switch (device) {
    case RETRO_DEVICE_JOYPAD:
        return (id < 16 && g_fe.pad[id]) ? 1 : 0;
    case RETRO_DEVICE_MOUSE:
        switch (id) {
        case RETRO_DEVICE_ID_MOUSE_X: return (int16_t)std::clamp(g_fe.mouse_dx, -32767, 32767);
        case RETRO_DEVICE_ID_MOUSE_Y: return (int16_t)std::clamp(g_fe.mouse_dy, -32767, 32767);
        case RETRO_DEVICE_ID_MOUSE_LEFT: return g_fe.mouse_l ? 1 : 0;
        case RETRO_DEVICE_ID_MOUSE_RIGHT: return g_fe.mouse_r ? 1 : 0;
        default: return 0;
        }
    case RETRO_DEVICE_POINTER:
        if (index != 0) return 0;
        switch (id) {
        case RETRO_DEVICE_ID_POINTER_X: return (int16_t)g_fe.pointer_x;
        case RETRO_DEVICE_ID_POINTER_Y: return (int16_t)g_fe.pointer_y;
        case RETRO_DEVICE_ID_POINTER_PRESSED: return g_fe.pointer_down ? 1 : 0;
        case RETRO_DEVICE_ID_POINTER_COUNT: return (g_fe.pointer_down || g_fe.pointer_x || g_fe.pointer_y) ? 1 : 0;
        default: return 0;
        }
    case RETRO_DEVICE_KEYBOARD:
        return (id < RETROK_LAST && g_fe.keys.count(id)) ? 1 : 0;
    case RETRO_DEVICE_ANALOG:
        if (index == RETRO_DEVICE_INDEX_ANALOG_LEFT) {
            if (id == RETRO_DEVICE_ID_ANALOG_X) return g_fe.ax;
            if (id == RETRO_DEVICE_ID_ANALOG_Y) return g_fe.ay;
        }
        return 0;
    default:
        return 0;
    }
}

// ---------------------------------------------------------------- top picture (XRGB8888)

// Copy an XRGB8888 frame (DOSBox Pure's pixel format, fw x fh) into the canvas, aspect-fitted
// and nearest-neighbour scaled. Clear only borders: the picture's size can change
// between frames (text mode, VGA, SVGA), and the bars must not keep an old picture's pixels.
void draw_frame_xrgb(Canvas &c, const uint32_t *pix, int fw, int fh)
{
    if (!pix || fw <= 0 || fh <= 0) {
        fill_phys(c, 0, 0, c.w, c.h, 0);
        return;
    }
    const double sc = std::min((double)c.w / fw, (double)c.h / fh);
    const int dw = std::max(1, (int)std::lround(fw * sc));
    const int dh = std::max(1, (int)std::lround(fh * sc));
    const int x0 = (c.w - dw) / 2;
    const int y0 = (c.h - dh) / 2;
    // Only clear the bars. Every pixel inside the viewport is replaced below.
    if (y0) fill_phys(c, 0, 0, c.w, y0, 0);
    if (y0+dh < c.h) fill_phys(c, 0, y0+dh, c.w, c.h, 0);
    if (x0) fill_phys(c, 0, y0, x0, y0+dh, 0);
    if (x0+dw < c.w) fill_phys(c, x0+dw, y0, c.w, y0+dh, 0);
    static std::vector<int> cols;
    static std::vector<uint32_t> out;
    static int last_fw = 0;
    if (last_fw != fw || (int)cols.size() != dw) {
        cols.resize(dw);
        for (int x = 0; x < dw; ++x) cols[x] = (int64_t)x * fw / dw;
        last_fw = fw;
    }
    if ((int)out.size() < dw) out.resize(dw);
    int y = 0;
    while (y < dh) {
        int sy = (int)(((int64_t)y * fh) / dh);
        if (sy >= fh) sy = fh - 1;
        int y_end = y + 1;
        while (y_end < dh && (int)(((int64_t)y_end * fh) / dh) == sy) ++y_end;
        const uint32_t *src = pix + (size_t)sy * fw;
        for (int x = 0; x < dw; ++x) out[x] = src[cols[x]] & 0x00ffffffu;
        for (int yy = y; yy < y_end; ++yy)
            std::memcpy(c.px + (size_t)(y0 + yy) * c.w + x0, out.data(), (size_t)dw * 4);
        y = y_end;
    }
}

// ---------------------------------------------------------------- keyboard pages
// Key codes are libretro RETROK_* values, sent to the core through its retro_keyboard_callback
// (and held in g_fe.keys for the core's input_state polls). chord = hold Left Shift with the key.

struct KeyDef {
    const char *label;
    unsigned code;
    float width;
    bool chord;
};

struct KeyRect {
    double x = 0, y = 0, w = 0, h = 0;
    KeyDef def{};
};

struct Page {
    std::string name;
    std::vector<std::vector<KeyDef>> rows;
    std::vector<KeyRect> rects;
};

KeyDef K(const char *label, unsigned code, float width = 1.0f, bool chord = false)
{
    return KeyDef{label, code, width, chord};
}

std::vector<Page> build_pages()
{
    std::vector<Page> pages;

    Page dos;
    dos.name = "DOS";
    dos.rows.push_back({K("Esc", RETROK_ESCAPE, 1.2f), K("1", RETROK_1), K("2", RETROK_2), K("3", RETROK_3),
                        K("4", RETROK_4), K("5", RETROK_5), K("6", RETROK_6), K("7", RETROK_7),
                        K("8", RETROK_8), K("9", RETROK_9), K("0", RETROK_0), K("-", RETROK_MINUS),
                        K("=", RETROK_EQUALS), K("Back", RETROK_BACKSPACE, 1.5f)});
    dos.rows.push_back({K("Tab", RETROK_TAB, 1.3f), K("q", RETROK_q), K("w", RETROK_w), K("e", RETROK_e),
                        K("r", RETROK_r), K("t", RETROK_t), K("y", RETROK_y), K("u", RETROK_u),
                        K("i", RETROK_i), K("o", RETROK_o), K("p", RETROK_p),
                        K("[", RETROK_LEFTBRACKET), K("]", RETROK_RIGHTBRACKET), K("\\", RETROK_BACKSLASH, 1.1f)});
    dos.rows.push_back({K("Caps", RETROK_CAPSLOCK, 1.4f), K("a", RETROK_a), K("s", RETROK_s), K("d", RETROK_d),
                        K("f", RETROK_f), K("g", RETROK_g), K("h", RETROK_h), K("j", RETROK_j),
                        K("k", RETROK_k), K("l", RETROK_l), K(";", RETROK_SEMICOLON),
                        K("'", RETROK_QUOTE), K("Enter", RETROK_RETURN, 1.6f)});
    dos.rows.push_back({K("Shift", RETROK_LSHIFT, 1.5f), K("z", RETROK_z), K("x", RETROK_x), K("c", RETROK_c),
                        K("v", RETROK_v), K("b", RETROK_b), K("n", RETROK_n), K("m", RETROK_m),
                        K(",", RETROK_COMMA), K(".", RETROK_PERIOD), K("/", RETROK_SLASH),
                        K("Shift", RETROK_RSHIFT, 1.6f)});
    dos.rows.push_back({K("Ctrl", RETROK_LCTRL, 1.2f), K("Alt", RETROK_LALT, 1.2f),
                        K("Space", RETROK_SPACE, 4.0f), K("Alt", RETROK_RALT, 1.2f),
                        K("Ctrl", RETROK_RCTRL, 1.2f), K("Left", RETROK_LEFT), K("Down", RETROK_DOWN),
                        K("Up", RETROK_UP), K("Right", RETROK_RIGHT)});
    pages.push_back(std::move(dos));

    Page fn;
    fn.name = "F/NAV";
    fn.rows.push_back({K("Esc", RETROK_ESCAPE, 1.2f), K("F1", RETROK_F1), K("F2", RETROK_F2), K("F3", RETROK_F3),
                       K("F4", RETROK_F4), K("F5", RETROK_F5), K("F6", RETROK_F6), K("F7", RETROK_F7),
                       K("F8", RETROK_F8), K("F9", RETROK_F9), K("F10", RETROK_F10), K("F11", RETROK_F11),
                       K("F12", RETROK_F12)});
    fn.rows.push_back({K("~", RETROK_BACKQUOTE, 1.0f, true), K("!", RETROK_1, 1.0f, true),
                       K("@", RETROK_2, 1.0f, true), K("#", RETROK_3, 1.0f, true),
                       K("$", RETROK_4, 1.0f, true), K("%", RETROK_5, 1.0f, true),
                       K("^", RETROK_6, 1.0f, true), K("&", RETROK_7, 1.0f, true),
                       K("*", RETROK_8, 1.0f, true), K("(", RETROK_9, 1.0f, true),
                       K(")", RETROK_0, 1.0f, true), K("_", RETROK_MINUS, 1.0f, true),
                       K("+", RETROK_EQUALS, 1.0f, true), K("Back", RETROK_BACKSPACE, 1.5f)});
    fn.rows.push_back({K("`", RETROK_BACKQUOTE), K("{", RETROK_LEFTBRACKET, 1.0f, true),
                       K("}", RETROK_RIGHTBRACKET, 1.0f, true), K("|", RETROK_BACKSLASH, 1.0f, true),
                       K(":", RETROK_SEMICOLON, 1.0f, true), K("\"", RETROK_QUOTE, 1.0f, true),
                       K("<", RETROK_COMMA, 1.0f, true), K(">", RETROK_PERIOD, 1.0f, true),
                       K("?", RETROK_SLASH, 1.0f, true), K("Ins", RETROK_INSERT), K("Home", RETROK_HOME),
                       K("PgUp", RETROK_PAGEUP), K("Del", RETROK_DELETE, 1.1f), K("End", RETROK_END)});
    fn.rows.push_back({K("PgDn", RETROK_PAGEDOWN, 1.1f), K("PrtSc", RETROK_PRINT, 1.1f),
                       K("Pause", RETROK_PAUSE), K("ScrLk", RETROK_SCROLLOCK, 1.1f),
                       K("NumLk", RETROK_NUMLOCK, 1.1f), K("KP/", RETROK_KP_DIVIDE), K("KP*", RETROK_KP_MULTIPLY),
                       K("KP-", RETROK_KP_MINUS), K("7", RETROK_KP7), K("8", RETROK_KP8), K("9", RETROK_KP9)});
    fn.rows.push_back({K("KP+", RETROK_KP_PLUS, 1.1f), K("4", RETROK_KP4), K("5", RETROK_KP5), K("6", RETROK_KP6),
                       K("1", RETROK_KP1), K("2", RETROK_KP2), K("3", RETROK_KP3), K("0", RETROK_KP0),
                       K(".", RETROK_KP_PERIOD), K("KPEnt", RETROK_KP_ENTER, 1.4f)});
    pages.push_back(std::move(fn));

    const double X0 = 4.0, Y0 = 26.0, W = 632.0, ROW_H = 50.0, GAP = 3.0;
    for (Page &pg : pages) {
        const int nrows = (int)pg.rows.size();
        for (int r = 0; r < nrows; ++r) {
            const auto &row = pg.rows[r];
            float units = 0;
            for (const KeyDef &k : row) units += k.width;
            const double avail = W - GAP * (double)((int)row.size() - 1);
            const double unit = avail / units;
            double x = X0;
            const double y = Y0 + r * (ROW_H + GAP);
            for (const KeyDef &k : row) {
                KeyRect kr;
                kr.x = x;
                kr.y = y;
                kr.w = unit * k.width;
                kr.h = ROW_H;
                kr.def = k;
                pg.rects.push_back(kr);
                x += kr.w + GAP;
            }
        }
    }
    return pages;
}

// bottom-area layout (logical 640x480)
constexpr double kPadX = 4, kPadY = 294, kPadW = 414, kPadH = 180;
constexpr double kMouseX = 422, kMouseW = 118, kMouseH = 86;
constexpr double kMouseLY = 294, kMouseRY = 388;
constexpr double kTabX = 544, kTabW = 92, kTabH = 58;
constexpr double kTabY[3] = {294, 354, 414};

inline bool in_rect(double x, double y, double rx, double ry, double rw, double rh)
{
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

// ---------------------------------------------------------------- options / App

struct Options {
    std::string rom, data_dir, core_path, save_dir, states_root, screenshots, log_path;
    bool no_audio = false;
    bool headless = false;
    int frames = 300;
};

bool file_exists(const std::string &p)
{
    struct stat st;
    return ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

std::string lower_ext(const std::string &path)
{
    std::string ext = fs::path(path).extension().string();
    if (!ext.empty() && ext[0] == '.') ext.erase(0, 1);
    for (char &c : ext) c = (char)std::tolower((unsigned char)c);
    return ext;
}

std::string safe_name(const std::string &path)
{
    std::string base = fs::path(path).stem().string();
    std::string out;
    for (char c : base) {
        const unsigned char u = (unsigned char)c;
        if ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || c == '-' || c == '_')
            out.push_back(c);
        else
            out.push_back('_');
    }
    if (out.empty()) out = "game";
    return out;
}

// UTF-8 ROM names. Only the picker uses FreeType; never alter the path passed to the core.
struct PickerFont {
    FT_Library lib = nullptr;
    FT_Face face = nullptr;
    PickerFont() {
        const char *path = std::getenv("BANANOS_DOS_FONT");
        if (!path) path = "/usr/share/banana/rnds/fonts/fusion-pixel-12px-proportional-zh_hans.ttf";
        if (FT_Init_FreeType(&lib) || FT_New_Face(lib, path, 0, &face))
            g_log.line("picker: cannot open font %s", path);
    }
    ~PickerFont() {
        if (face) FT_Done_Face(face);
        if (lib) FT_Done_FreeType(lib);
    }
};

void draw_label(Canvas &c, int x, int y, const std::string &s, uint32_t color, int size)
{
    static PickerFont font;
    FT_Face face = font.face;
    const int px = std::lround(size * c.s);
    const bool ready = face && !FT_Set_Pixel_Sizes(face, 0, px);
    int pen = std::lround(x * c.s);
    const int base = std::lround(y * c.s) + px * 5 / 6;
    for (size_t i = 0; i < s.size();) {
        unsigned cp = (unsigned char)s[i++];
        if (cp >= 128) {
            int n = cp < 194 || cp > 244 ? 0 : cp < 224 ? 1 : cp < 240 ? 2 : 3;
            cp = n ? cp & (63u >> n) : '?';
            while (n--) {
                if (i == s.size() || (s[i] & 192) != 128) { cp = '?'; break; }
                cp = (cp << 6) | (s[i++] & 63);
            }
        }
        if (!ready || !FT_Get_Char_Index(face, cp) ||
            FT_Load_Char(face, cp, FT_LOAD_RENDER | FT_LOAD_NO_HINTING)) {
            char b[] = {char(cp >= 32 && cp < 127 ? cp : '?'), 0};
            draw_text(c, pen / c.s, y, b, color, size / 16.);
            pen += px / 2;
        } else {
            auto g = face->glyph;
            const auto &bm = g->bitmap;
            int advance = int((g->advance.x + 32) >> 6);
            if (pen + advance > c.w - 12*c.s) break;
            for (unsigned r = 0; r < bm.rows; ++r) {
                int yy = base - g->bitmap_top + int(r);
                if (yy < 0 || yy >= c.h) continue;
                for (unsigned j = 0; j < bm.width; ++j) {
                    int xx = pen + g->bitmap_left + int(j);
                    if (xx >= 0 && xx < c.w && bm.buffer[int(r)*bm.pitch+j] >= 100)
                        c.px[size_t(yy)*c.w + xx] = color;
                }
            }
            pen += advance;
        }
        if (pen >= c.w - 12*c.s) break;
    }
}

class App {
public:
    App(Options &o, CoreLib &core) : o_(o), core_(core)
    {
        pages_ = build_pages();
        fps_t0_ = now_sec();
    }

    ~App()
    {
        for (int s = 0; s < 10; ++s) release_key(s);
        for (int s = 0; s < 10; ++s)
            if (slots_[s].mode == Slot::MouseBtn) {
                if (slots_[s].mbtn == 1) g_fe.mouse_l = false;
                if (slots_[s].mbtn == 2) g_fe.mouse_r = false;
            }
        g_fe.pad[0] = false;
        for (bool &b : g_fe.pad) b = false;
        g_fe.mouse_dx = g_fe.mouse_dy = 0;
        g_fe.pointer_down = false;
    }

    bool quit = false;
    bool ui_visible = true;
    bool show_fps = false;
    bool fast_forward = false;
    double fps = 0.0;
    uint64_t frames = 0;
    std::string toast;
    double toast_until = 0.0;
    int state_slot = 1;

    void set_toast(const std::string &t) { toast = t; toast_until = now_sec() + 1.8; }

    // ---- touch ----
    void touch_down(int s, double lx, double ly)
    {
        Slot &sl = slots_[s];
        if (sl.mode == Slot::Key) release_key(s);
        sl = Slot{};
        sl.mode = Slot::None;
        sl.lx = sl.last_x = sl.start_x = lx;
        sl.ly = sl.last_y = sl.start_y = ly;
        sl.t0 = now_sec();
        if (!ui_visible) return;

        for (int i = 0; i < (int)pages_.size(); ++i) {
            if (in_rect(lx, ly, kTabX, kTabY[i], kTabW, kTabH)) {
                if (page_ != i) { page_ = i; set_toast(pages_[page_].name); }
                sl.mode = Slot::Tab;
                return;
            }
        }
        const Page &pg = pages_[page_];
        for (size_t i = 0; i < pg.rects.size(); ++i) {
            const KeyRect &kr = pg.rects[i];
            if (in_rect(lx, ly, kr.x, kr.y, kr.w, kr.h)) {
                press_key(s, (int)i);
                sl.mode = Slot::Key;
                return;
            }
        }
        if (in_rect(lx, ly, kMouseX, kMouseLY, kMouseW, kMouseH)) {
            sl.mode = Slot::MouseBtn;
            sl.mbtn = 1;
            g_fe.mouse_l = true;
            return;
        }
        if (in_rect(lx, ly, kMouseX, kMouseRY, kMouseW, kMouseH)) {
            sl.mode = Slot::MouseBtn;
            sl.mbtn = 2;
            g_fe.mouse_r = true;
            return;
        }
        if (in_rect(lx, ly, kPadX, kPadY, kPadW, kPadH)) {
            sl.mode = Slot::Pad;
            g_fe.pointer_down = true;
            pointer_at(lx, ly);
            return;
        }
    }

    void touch_move(int s, double lx, double ly)
    {
        Slot &sl = slots_[s];
        sl.lx = lx;
        sl.ly = ly;
        if (sl.mode == Slot::Key) {
            const Page &pg = pages_[sl.page];
            int hit = -1;
            for (size_t i = 0; i < pg.rects.size(); ++i) {
                const KeyRect &kr = pg.rects[i];
                if (in_rect(lx, ly, kr.x, kr.y, kr.w, kr.h)) { hit = (int)i; break; }
            }
            if (hit != sl.key) {
                release_key(s);
                if (hit >= 0) { press_key(s, hit); sl.mode = Slot::Key; }
                else sl.mode = Slot::None;
            }
        } else if (sl.mode == Slot::Pad) {
            const double dx = (lx - sl.last_x) * 1.0 + sl.fx;
            const double dy = (ly - sl.last_y) * 1.0 + sl.fy;
            const int ix = (int)dx, iy = (int)dy;
            sl.fx = dx - ix;
            sl.fy = dy - iy;
            if (ix || iy) {
                g_fe.mouse_dx += ix;
                g_fe.mouse_dy += iy;
            }
            if (std::hypot(lx - sl.start_x, ly - sl.start_y) > 5.0) sl.moved = true;
            pointer_at(lx, ly);
        }
        sl.last_x = lx;
        sl.last_y = ly;
    }

    void touch_up(int s)
    {
        Slot &sl = slots_[s];
        if (sl.mode == Slot::Key) release_key(s);
        else if (sl.mode == Slot::Pad) {
            g_fe.pointer_down = false;
            if (!sl.moved && now_sec() - sl.t0 < 0.30) {
                // tap = left click for one frame
                g_fe.mouse_l = true;
                tap_l_pending_ = true;
            }
        } else if (sl.mode == Slot::MouseBtn && sl.mbtn) {
            if (sl.mbtn == 1) g_fe.mouse_l = false;
            if (sl.mbtn == 2) g_fe.mouse_r = false;
        }
        sl = Slot{};
        sl.mode = Slot::None;
    }

    // called after retro_run(): the core has sampled this frame's mouse state
    void after_run()
    {
        g_fe.mouse_dx = 0;
        g_fe.mouse_dy = 0;
        if (tap_l_pending_) {
            g_fe.mouse_l = false;
            tap_l_pending_ = false;
        }
    }

    // ---- gamepad ----
    void pad_key(int code, bool down)
    {
        if (code == BTN_MODE) {
            f_down_ = down;
            if (!down) {
                fast_forward = false;
                g_fe.fast_forward = false;
                if (l3_held_) { // release the core-menu press given by F + X
                    g_fe.pad[RETRO_DEVICE_ID_JOYPAD_L3] = false;
                    l3_held_ = false;
                }
            }
            return;
        }
        if (down && f_down_) {
            switch (code) {
            case BTN_START: quit = true; break;
            case BTN_TR: save_state(); break;
            case BTN_TL: load_state(); break;
            case BTN_NORTH: // DOSBox Pure's own menu (the core's L3): start menu, discs, core options, its keyboard
                g_fe.pad[RETRO_DEVICE_ID_JOYPAD_L3] = true;
                l3_held_ = true;
                break;
            case BTN_SELECT: screenshot(); break;
            case BTN_SOUTH: ui_visible = !ui_visible; set_toast(ui_visible ? "Keyboard on" : "Keyboard off"); break;
            case BTN_WEST: show_fps = !show_fps; break;
            case BTN_TR2: fast_forward = true; g_fe.fast_forward = true; break;
            case BTN_DPAD_UP: state_slot = state_slot % 9 + 1; set_toast("Slot " + std::to_string(state_slot)); break;
            case BTN_DPAD_DOWN: state_slot = (state_slot + 7) % 9 + 1; set_toast("Slot " + std::to_string(state_slot)); break;
            default: break;
            }
            return;
        }
        int id = -1;
        switch (code) {
        case BTN_EAST: id = RETRO_DEVICE_ID_JOYPAD_A; break;
        case BTN_SOUTH: id = RETRO_DEVICE_ID_JOYPAD_B; break;
        case BTN_NORTH: id = RETRO_DEVICE_ID_JOYPAD_X; break;
        case BTN_WEST: id = RETRO_DEVICE_ID_JOYPAD_Y; break;
        case BTN_START: id = RETRO_DEVICE_ID_JOYPAD_START; break;
        case BTN_SELECT: id = RETRO_DEVICE_ID_JOYPAD_SELECT; break;
        case BTN_DPAD_UP: id = RETRO_DEVICE_ID_JOYPAD_UP; break;
        case BTN_DPAD_DOWN: id = RETRO_DEVICE_ID_JOYPAD_DOWN; break;
        case BTN_DPAD_LEFT: id = RETRO_DEVICE_ID_JOYPAD_LEFT; break;
        case BTN_DPAD_RIGHT: id = RETRO_DEVICE_ID_JOYPAD_RIGHT; break;
        case BTN_TL: id = RETRO_DEVICE_ID_JOYPAD_L; break;
        case BTN_TR: id = RETRO_DEVICE_ID_JOYPAD_R; break;
        case BTN_TL2: id = RETRO_DEVICE_ID_JOYPAD_L2; break;
        case BTN_TR2:
            id = RETRO_DEVICE_ID_JOYPAD_R2;
            if (!down) { fast_forward = false; g_fe.fast_forward = false; }
            break;
        default: break;
        }
        if (id >= 0) g_fe.pad[id] = down;
    }

    // stick (called once per loop)
    void apply_stick(double x_norm, double y_norm)
    {
        if (f_down_) {
            g_fe.ax = g_fe.ay = 0;
            return;
        }
        g_fe.ax = (int16_t)std::lround(std::clamp(x_norm, -1.0, 1.0) * 32767.0);
        g_fe.ay = (int16_t)std::lround(std::clamp(y_norm, -1.0, 1.0) * 32767.0);
    }

    // ---- keyboard to core ----
    void send_key(unsigned k, bool down)
    {
        if (down) g_fe.keys.insert(k);
        else g_fe.keys.erase(k);
        if (!g_fe.kbd_cb) return;
        uint16_t mods = 0;
        if (g_fe.keys.count(RETROK_LSHIFT) || g_fe.keys.count(RETROK_RSHIFT)) mods |= RETROKMOD_SHIFT;
        if (g_fe.keys.count(RETROK_LCTRL) || g_fe.keys.count(RETROK_RCTRL)) mods |= RETROKMOD_CTRL;
        if (g_fe.keys.count(RETROK_LALT) || g_fe.keys.count(RETROK_RALT)) mods |= RETROKMOD_ALT;
        if (g_fe.keys.count(RETROK_NUMLOCK)) mods |= RETROKMOD_NUMLOCK;
        if (g_fe.keys.count(RETROK_CAPSLOCK)) mods |= RETROKMOD_CAPSLOCK;
        if (g_fe.keys.count(RETROK_SCROLLOCK)) mods |= RETROKMOD_SCROLLOCK;
        g_fe.kbd_cb(down, k, 0, mods);
    }

    // ---- state / screenshot ----
    std::string state_path() const
    {
        return o_.states_root + "/" + safe_name(o_.rom) + ".slot" + std::to_string(state_slot);
    }

    void save_state()
    {
        const size_t sz = core_.serialize_size ? core_.serialize_size() : 0;
        if (!sz) { set_toast("Save failed"); g_log.line("bananos-dos: save_state: no state from core"); return; }
        std::vector<uint8_t> buf(sz);
        if (!core_.serialize(buf.data(), sz)) {
            set_toast("Save failed");
            g_log.line("bananos-dos: save_state failed");
            return;
        }
        std::error_code ec;
        fs::create_directories(o_.states_root, ec);
        const std::string path = state_path();
        FILE *f = std::fopen(path.c_str(), "wb");
        const bool ok = f && std::fwrite(buf.data(), 1, sz, f) == sz;
        if (f) std::fclose(f);
        if (!ok) { set_toast("Save failed"); g_log.line("bananos-dos: save_state: cannot write %s", path.c_str()); return; }
        set_toast("Saved slot " + std::to_string(state_slot));
        g_log.line("bananos-dos: saved state %s (%zu bytes)", path.c_str(), sz);
    }

    void load_state()
    {
        const std::string path = state_path();
        FILE *f = std::fopen(path.c_str(), "rb");
        if (!f) { set_toast("No state in slot " + std::to_string(state_slot)); return; }
        std::fseek(f, 0, SEEK_END);
        const long n = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (n <= 0) { std::fclose(f); set_toast("Load failed"); return; }
        std::vector<uint8_t> buf((size_t)n);
        const size_t got = std::fread(buf.data(), 1, buf.size(), f);
        std::fclose(f);
        const bool ok = got == buf.size() && core_.unserialize(buf.data(), buf.size());
        set_toast(ok ? "Loaded slot " + std::to_string(state_slot) : "Load failed");
        g_log.line("bananos-dos: load_state %s: %s (%zu bytes)", path.c_str(), ok ? "ok" : "failed", buf.size());
    }

    void screenshot()
    {
        if (!disp_) return;
        std::string err;
        if (!write_bmp_top(*disp_, err)) { set_toast("Screenshot failed"); g_log.line("bananos-dos: screenshot: %s", err.c_str()); }
        else set_toast("Screenshot saved");
    }

    void set_display(const KmsDisplay *d) { disp_ = d; }

    bool write_bmp_top(const KmsDisplay &disp, std::string &err);

    // ---- drawing ----
    void draw_bottom(Canvas &c, int buf_idx)
    {
        uint64_t sig = 1469598103934665603ull;
        const auto mix = [&sig](uint64_t v) { sig ^= v; sig *= 1099511628211ull; };
        mix(ui_visible ? 0x11 : 0x22);
        mix((uint64_t)c.w * 1315423911u + (uint64_t)c.h);
        if (ui_visible) {
            mix((uint64_t)page_ + 1);
            if (show_fps) mix((uint64_t)(int)(fps * 10.0) + 0x1000);
            if (!toast.empty() && now_sec() < toast_until)
                for (unsigned char ch : toast) mix((uint64_t)ch + 0x2000);
            mix(g_fe.mouse_l ? 0x3001 : 0x3000);
            mix(g_fe.mouse_r ? 0x3003 : 0x3002);
            const Page &pg = pages_[page_];
            for (size_t i = 0; i < pg.rects.size(); ++i) {
                bool pressed = false;
                for (int s = 0; s < 10; ++s)
                    if (slots_[s].mode == Slot::Key && slots_[s].page == page_ && slots_[s].key == (int)i) {
                        pressed = true;
                        break;
                    }
                if (pressed) mix((uint64_t)i + 0x4000);
            }
        }
        if (sig != ui_sig_ || ui_w_ != c.w || ui_h_ != c.h) {
            ui_cache_.assign((size_t)c.w * c.h, 0);
            Canvas cv{ui_cache_.data(), c.w, c.h, c.s};
            render_bottom(cv);
            ui_sig_ = sig;
            ui_w_ = c.w;
            ui_h_ = c.h;
            ui_buf_sig_[0] = ui_buf_sig_[1] = ui_buf_sig_[2] = 0;
        }
        const int slot = buf_idx % 3;
        if (ui_buf_sig_[slot] != sig) {
            std::memcpy(c.px, ui_cache_.data(), (size_t)c.w * c.h * 4);
            ui_buf_sig_[slot] = sig;
        }
    }

    void render_bottom(Canvas &c)
    {
        fill_phys(c, 0, 0, c.w, c.h, 0x00101620);
        if (!ui_visible) {
            draw_text(c, 12, 10, "Keyboard off  (F + B)", 0x00687a90);
            return;
        }
        fill_rect(c, 0, 0, 640, 24, 0x001b2736);
        draw_text(c, 6, 4, "BananOS-DOS", 0x00d6e0ee);
        draw_text(c, 96, 4, pages_[page_].name.c_str(), 0x0078e0b0);
        if (show_fps) {
            char b[48];
            std::snprintf(b, sizeof(b), "%.1f fps", fps);
            draw_text(c, 540, 4, b, 0x00e8c050);
        }
        if (!toast.empty() && now_sec() < toast_until) {
            const int w = text_width_logical(toast.c_str());
            draw_text(c, (640 - w) / 2, 4, toast.c_str(), 0x00ffd870);
        }

        const Page &pg = pages_[page_];
        for (size_t i = 0; i < pg.rects.size(); ++i) {
            const KeyRect &kr = pg.rects[i];
            bool pressed = false;
            for (int s = 0; s < 10; ++s)
                if (slots_[s].mode == Slot::Key && slots_[s].page == page_ && slots_[s].key == (int)i) pressed = true;
            fill_rect(c, kr.x, kr.y, kr.w, kr.h, pressed ? 0x003a6cb8 : 0x00253140);
            stroke_rect(c, kr.x, kr.y, kr.w, kr.h, 1.0, pressed ? 0x0078a8f0 : 0x00405062);
            const int tw = text_width_logical(kr.def.label);
            draw_text(c, kr.x + (kr.w - tw) / 2.0, kr.y + (kr.h - 16.0) / 2.0, kr.def.label,
                      pressed ? 0x00ffffff : 0x00d8e2ee);
        }

        // touchpad
        fill_rect(c, kPadX, kPadY, kPadW, kPadH, 0x0018222e);
        stroke_rect(c, kPadX, kPadY, kPadW, kPadH, 1.0, 0x00405062);
        draw_text(c, kPadX + kPadW / 2 - 32, kPadY + kPadH / 2 - 8, "Touchpad", 0x004c5e72);
        if (g_fe.pointer_down) {
            const double px = kPadX + (double)(g_fe.pointer_x + 32768) / 65535.0 * kPadW;
            const double py = kPadY + (double)(g_fe.pointer_y + 32768) / 65535.0 * kPadH;
            fill_rect(c, px - 6, py - 6, 12, 12, 0x0078a8f0);
        }

        // mouse buttons
        fill_rect(c, kMouseX, kMouseLY, kMouseW, kMouseH, g_fe.mouse_l ? 0x003a6cb8 : 0x00253140);
        stroke_rect(c, kMouseX, kMouseLY, kMouseW, kMouseH, 1.0, 0x00405062);
        draw_text(c, kMouseX + (kMouseW - 56) / 2.0, kMouseLY + (kMouseH - 16) / 2.0, "L-Click", 0x00d8e2ee);
        fill_rect(c, kMouseX, kMouseRY, kMouseW, kMouseH, g_fe.mouse_r ? 0x003a6cb8 : 0x00253140);
        stroke_rect(c, kMouseX, kMouseRY, kMouseW, kMouseH, 1.0, 0x00405062);
        draw_text(c, kMouseX + (kMouseW - 56) / 2.0, kMouseRY + (kMouseH - 16) / 2.0, "R-Click", 0x00d8e2ee);

        // page tabs
        for (int i = 0; i < (int)pages_.size() && i < 3; ++i) {
            const bool act = (page_ == i);
            fill_rect(c, kTabX, kTabY[i], kTabW, kTabH, act ? 0x003a6cb8 : 0x00253140);
            stroke_rect(c, kTabX, kTabY[i], kTabW, kTabH, 1.0, act ? 0x0078a8f0 : 0x00405062);
            const int tw = text_width_logical(pages_[i].name.c_str());
            draw_text(c, kTabX + (kTabW - tw) / 2.0, kTabY[i] + (kTabH - 16) / 2.0, pages_[i].name.c_str(),
                      act ? 0x00ffffff : 0x00c8d4e2);
        }
    }

    void update_fps()
    {
        const double t = now_sec();
        if (t - fps_t0_ >= 1.0) {
            fps = (double)(frames - fps_frames_) / (t - fps_t0_);
            fps_frames_ = frames;
            fps_t0_ = t;
        }
    }

private:
    struct Slot {
        enum Mode { None, Key, Pad, MouseBtn, Tab } mode = None;
        int key = -1;
        int page = -1;
        unsigned code = 0;
        bool chord = false;
        bool moved = false;
        int mbtn = 0;
        double lx = 0, ly = 0, last_x = 0, last_y = 0, start_x = 0, start_y = 0, t0 = 0;
        double fx = 0, fy = 0;
    };

    void pointer_at(double lx, double ly)
    {
        const double nx = std::clamp((lx - kPadX) / kPadW, 0.0, 1.0);
        const double ny = std::clamp((ly - kPadY) / kPadH, 0.0, 1.0);
        g_fe.pointer_x = (int)std::lround(nx * 65535.0) - 32768;
        g_fe.pointer_y = (int)std::lround(ny * 65535.0) - 32768;
    }

    void press_key(int s, int idx)
    {
        const KeyDef &k = pages_[page_].rects[idx].def;
        slots_[s].key = idx;
        slots_[s].page = page_;
        slots_[s].code = k.code;
        slots_[s].chord = k.chord;
        if (k.chord) send_key(RETROK_LSHIFT, true);
        send_key(k.code, true);
    }

    void release_key(int s)
    {
        Slot &sl = slots_[s];
        if (sl.mode != Slot::Key) return;
        if (sl.key >= 0) send_key(sl.code, false);
        if (sl.chord) send_key(RETROK_LSHIFT, false);
        sl.key = -1;
        sl.chord = false;
    }

    Options &o_;
    CoreLib &core_;
    std::vector<Page> pages_;
    int page_ = 0;
    const KmsDisplay *disp_ = nullptr;
    Slot slots_[10];
    bool f_down_ = false;
    bool l3_held_ = false;
    bool tap_l_pending_ = false;
    double fps_t0_ = 0;
    uint64_t fps_frames_ = 0;
    std::vector<uint32_t> ui_cache_;
    uint64_t ui_sig_ = 0, ui_buf_sig_[3] = {0, 0, 0};
    int ui_w_ = 0, ui_h_ = 0;
};

bool App::write_bmp_top(const KmsDisplay &disp, std::string &err)
{
    const int w = disp.width(0), h = disp.height(0);
    const uint32_t *px = disp.front_pixels(0);
    const std::string dir = o_.screenshots;
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::time_t t = std::time(nullptr);
    std::tm tmv{};
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char name[64];
    std::strftime(name, sizeof(name), "dos-%Y%m%d-%H%M%S.bmp", &tmv);
    const std::string path = dir + "/" + name;
    FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) { err = "cannot write " + path; return false; }
    const int rowbytes = (w * 3 + 3) & ~3;
    const uint32_t filesize = 54 + (uint32_t)rowbytes * (uint32_t)h;
    uint8_t hdr[54] = {0};
    hdr[0] = 'B'; hdr[1] = 'M';
    std::memcpy(hdr + 2, &filesize, 4);
    const uint32_t off = 54;
    std::memcpy(hdr + 10, &off, 4);
    const uint32_t bis = 40;
    std::memcpy(hdr + 14, &bis, 4);
    const int32_t ww = w, hh = h;
    std::memcpy(hdr + 18, &ww, 4);
    std::memcpy(hdr + 22, &hh, 4);
    const uint16_t planes = 1, bpp = 24;
    std::memcpy(hdr + 26, &planes, 2);
    std::memcpy(hdr + 28, &bpp, 2);
    const uint32_t imgsize = (uint32_t)rowbytes * (uint32_t)h;
    std::memcpy(hdr + 34, &imgsize, 4);
    std::fwrite(hdr, 1, sizeof(hdr), f);
    std::vector<uint8_t> row(rowbytes, 0);
    for (int y = h - 1; y >= 0; --y) {
        const uint32_t *src = px + (size_t)y * w;
        for (int x = 0; x < w; ++x) {
            const uint32_t p = src[x];
            row[x * 3 + 0] = (uint8_t)(p & 0xff);
            row[x * 3 + 1] = (uint8_t)((p >> 8) & 0xff);
            row[x * 3 + 2] = (uint8_t)((p >> 16) & 0xff);
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
    g_log.line("bananos-dos: screenshot %s", path.c_str());
    return true;
}

// ---------------------------------------------------------------- game picker

bool is_dos_ext(const std::string &ext)
{
    static const char *kExts[] = {"zip", "dosz", "iso", "chd", "cue", "ins", "img", "ima", "vhd", "m3u", "m3u8", "conf"};
    for (const char *e : kExts)
        if (ext == e) return true;
    return false;
}

struct RomEntry {
    std::string path;
    std::string label;
};

struct Picker {
    std::vector<RomEntry> items;
    int sel = 0;
    int scroll = 0;
    bool quit = false;
    bool accepted = false;
    int touch_action = -1;

    static void button_rect(int i, double &x, double &y, double &w, double &h)
    {
        switch (i) {
        case 0: x = 24; y = 236; w = 288; h = 104; break;   // UP
        case 1: x = 328; y = 236; w = 288; h = 104; break;  // DOWN
        case 2: x = 24; y = 356; w = 400; h = 100; break;   // PLAY
        default: x = 440; y = 356; w = 176; h = 100; break; // EXIT
        }
    }

    static bool in_button(double lx, double ly, double x, double y, double w, double h)
    {
        return lx >= x && ly >= y && lx <= x + w && ly <= y + h;
    }

    int hit_button(double lx, double ly) const
    {
        for (int i = 0; i < 4; ++i) {
            double x, y, w, h;
            button_rect(i, x, y, w, h);
            if (in_button(lx, ly, x, y, w, h)) return i;
        }
        return -1;
    }

    void scan()
    {
        items.clear();
        std::vector<std::string> roots;
        const char *env = std::getenv("BANANOS_DOS_ROMS");
        if (env && *env) {
            std::string cur;
            for (const char *p = env;; ++p) {
                if (*p == ':' || *p == 0) {
                    if (!cur.empty()) roots.push_back(cur);
                    cur.clear();
                    if (!*p) break;
                } else {
                    cur.push_back(*p);
                }
            }
        } else {
            roots = {"/data/roms/dos", "/data/roms/msdos", "/data/roms/ms-dos", "/data/roms/pc", "/roms/dos"};
        }
        std::string found_in;
        // BananaOS links /roms to /data/roms. Keep the first path for saves.
        using Identity = std::pair<dev_t, ino_t>;
        std::set<Identity> scanned, seen;
        for (const std::string &root : roots) {
            std::error_code ec;
            struct stat dirinfo{};
            if (::stat(root.c_str(), &dirinfo) || !S_ISDIR(dirinfo.st_mode) ||
                !scanned.emplace(dirinfo.st_dev, dirinfo.st_ino).second) continue;
            if (!found_in.empty()) found_in += ":";
            found_in += root;
            fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
            for (; !ec && it != end; it.increment(ec)) {
                const fs::path &p = it->path();
                const std::string name = p.filename().string();
                const bool dir = it->is_directory(ec);
                if (!name.empty() && name[0] == '.') {
                    if (dir) it.disable_recursion_pending();
                    continue;
                }
                if (dir && it.depth() >= 3) {
                    it.disable_recursion_pending();
                    continue;
                }
                if (dir || !it->is_regular_file(ec)) continue;
                if (!is_dos_ext(lower_ext(p.string()))) continue;
                RomEntry e;
                e.path = fs::absolute(p, ec).string();
                struct stat info{};
                if (ec || ::stat(e.path.c_str(), &info) ||
                    !seen.emplace(info.st_dev, info.st_ino).second) continue;
                e.label = fs::relative(p, root, ec).generic_string();
                if (e.label.empty()) e.label = name;
                items.push_back(std::move(e));
            }
        }
        std::sort(items.begin(), items.end(), [](const RomEntry &a, const RomEntry &b) {
            std::string la = a.label, lb = b.label;
            for (char &c : la) c = (char)std::tolower((unsigned char)c);
            for (char &c : lb) c = (char)std::tolower((unsigned char)c);
            return la < lb;
        });
        if (found_in.empty()) found_in = "(no roms folder)";
        g_log.line("bananos-dos: picker: %zu games in %s", items.size(), found_in.c_str());
    }

    void act(int i) // 0 UP, 1 DOWN, 2 PLAY, 3 EXIT
    {
        const int n = (int)items.size();
        if (i == 0 && n > 0) sel = (sel + n - 1) % n;
        else if (i == 1 && n > 0) sel = (sel + 1) % n;
        else if (i == 2 && n > 0) accepted = true;
        else if (i == 3) quit = true;
    }

    void pad_key(int code, bool down)
    {
        if (!down) return;
        switch (code) {
        case BTN_DPAD_UP: act(0); break;
        case BTN_DPAD_DOWN: act(1); break;
        case BTN_DPAD_LEFT: for (int k = 0; k < 10; ++k) act(0); break;
        case BTN_DPAD_RIGHT: for (int k = 0; k < 10; ++k) act(1); break;
        case BTN_EAST: case BTN_START: act(2); break;
        case BTN_SOUTH: case BTN_SELECT: act(3); break;
        default: break;
        }
    }

    void apply_stick(double, double) {}

    void touch_down(int s, double lx, double ly)
    {
        if (s != 0) return;
        touch_action = hit_button(lx, ly);
    }

    void touch_move(int, double, double) {}

    void touch_up(int s)
    {
        if (s != 0) return;
        if (touch_action >= 0) {
            const int a = touch_action;
            touch_action = -1;
            act(a);
        }
    }

    void draw(Canvas &top, Canvas &bottom)
    {
        const int n = (int)items.size();
        fill_phys(top, 0, 0, top.w, top.h, 0x00101620);
        fill_rect(top, 0, 0, 640, 46, 0x001b2736);
        fill_rect(top, 0, 44, 640, 2, 0x00c8503c);
        draw_text(top, 18, 14, "DOS LIBRARY  1.0.1", 0x00d6e0ee, 2.0);
        char buf[128];
        if (n > 0) {
            std::snprintf(buf, sizeof(buf), "%d/%d", sel + 1, n);
            draw_text(top, 640 - 18 - (int)std::strlen(buf) * 16, 14, buf, 0x0078e0b0, 2.0);
            const int rows = 10;
            if (sel < scroll) scroll = sel;
            if (sel >= scroll + rows) scroll = sel - rows + 1;
            if (scroll > n - rows) scroll = std::max(0, n - rows);
            for (int r = 0; r < rows && scroll + r < n; ++r) {
                const int idx = scroll + r;
                const double y = 62 + r * 36;
                if (idx == sel) {
                    fill_rect(top, 12, y, 616, 34, 0x003a6cb8);
                    fill_rect(top, 12, y, 4, 34, 0x00f0c060);
                }
                if (idx == sel) draw_text(top, 24, y + 3, ">", 0xffffff, 2.);
                draw_label(top, 52, y + 5, items[idx].label, idx == sel ? 0xffffff : 0xc8d4e2, 24);
            }
            draw_text(top, 16, 440, "D-PAD choose   A/START play   B exit", 0x00687a90, 1.0);
        } else {
            draw_text(top, 24, 100, "NO DOS GAMES FOUND", 0x00e8c050, 2.0);
            draw_text(top, 24, 150, "Put .zip .dosz .iso .chd .img in", 0x00c8d4e2, 1.0);
            draw_text(top, 24, 172, "/data/roms/dos/ and start again.", 0x00c8d4e2, 1.0);
            draw_text(top, 16, 440, "B / EXIT to leave", 0x00687a90, 1.0);
        }
        fill_phys(bottom, 0, 0, bottom.w, bottom.h, 0x00101620);
        fill_rect(bottom, 0, 0, 640, 24, 0x001b2736);
        draw_text(bottom, 6, 4, "BananOS-DOS", 0x00d6e0ee);
        draw_text(bottom, 150, 4, "GAME PICKER", 0x0078e0b0);
        if (n > 0) {
            draw_label(bottom, 12, 38, items[sel].label, 0xffd870, 18);
        } else {
            draw_text(bottom, 12, 40, "no games", 0x00ffd870);
        }
        static const char *kNames[4] = {"UP", "DOWN", "PLAY", "EXIT"};
        for (int i = 0; i < 4; ++i) {
            double x, y, w, h;
            button_rect(i, x, y, w, h);
            const bool hot = (touch_action == i);
            fill_rect(bottom, x, y, w, h, hot ? 0x003a6cb8 : 0x00253140);
            stroke_rect(bottom, x, y, w, h, 2.0, hot ? 0x0078a8f0 : 0x00405062);
            const int tw = text_width_logical(kNames[i], 2.0);
            draw_text(bottom, x + (w - tw) / 2.0, y + (h - 32.0) / 2.0, kNames[i],
                      hot ? 0x00ffffff : 0x00d8e2ee, 2.0);
        }
        draw_text(bottom, 24, 460, "or: D-PAD move  A/START play  B exit", 0x00687a90, 1.0);
    }

    const std::string &chosen() const { return items[sel].path; }
};

void usage(const char *prog)
{
    std::fprintf(stderr,
        "usage: %s [game] [options]\n"
        "  (no game: list the DOS games in /data/roms/dos and let the player pick one)\n"
        "  --data DIR         app data folder (default $BANANOS_DOS_DATA or /data/bananos-dos)\n"
        "  --core PATH        libretro core (default $BANANOS_DOS_CORE or <data>/lib/dosbox_pure_libretro.so)\n"
        "  --states DIR       save-state root (default <data>/states)\n"
        "  --screenshots DIR  screenshot folder (default /data/screenshots)\n"
        "  --log PATH         log file\n"
        "  --no-audio         don't open ALSA\n"
        "  --headless         run without display/input/audio (test)\n"
        "  --frames N         headless frame count\n"
        "  -h, --help         this text\n"
        "Core options are read from <data>/bananos-dos.conf as 'key = value' lines\n"
        "(any dosbox_pure_* option, e.g. dosbox_pure_memory_size = 32).\n",
        prog);
}

void read_conf(const std::string &path, std::map<std::string, std::string> &vars)
{
    FILE *f = std::fopen(path.c_str(), "r");
    if (!f) return;
    char line[512];
    while (std::fgets(line, sizeof(line), f)) {
        char *hash = std::strchr(line, '#');
        if (hash) *hash = 0;
        char *eq = std::strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        std::string key(line), val(eq + 1);
        auto trim = [](std::string &s) {
            while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r')) s.pop_back();
            size_t i = 0;
            while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
            if (i) s.erase(0, i);
        };
        trim(key);
        trim(val);
        if (key.rfind("dosbox_pure_", 0) == 0 && !val.empty()) vars[key] = val;
    }
    std::fclose(f);
}

} // namespace

int main(int argc, char **argv)
{
    Options o;
    const char *env_data = std::getenv("BANANOS_DOS_DATA");
    o.data_dir = env_data && *env_data ? env_data : "/data/bananos-dos";
    std::string arg_core, arg_states, arg_shots, arg_log;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto need = [&](const char *name) -> std::string {
            if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", name); std::exit(2); }
            return argv[++i];
        };
        if (a == "--headless") o.headless = true;
        else if (a == "--no-audio") o.no_audio = true;
        else if (a == "--frames") o.frames = std::atoi(need("--frames").c_str());
        else if (a == "--data") o.data_dir = need("--data");
        else if (a == "--core") arg_core = need("--core");
        else if (a == "--states") arg_states = need("--states");
        else if (a == "--screenshots") arg_shots = need("--screenshots");
        else if (a == "--log") arg_log = need("--log");
        else if (a == "-h" || a == "--help") { usage(argv[0]); return 0; }
        else if (!a.empty() && a[0] == '-') { std::fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
        else if (o.rom.empty()) o.rom = a;
        else { std::fprintf(stderr, "unexpected argument %s\n", a.c_str()); return 2; }
    }
    if (o.rom.empty() && o.headless) { usage(argv[0]); return 2; }

    o.states_root = arg_states.empty() ? o.data_dir + "/states" : arg_states;
    o.screenshots = arg_shots.empty() ? "/data/screenshots" : arg_shots;
    o.log_path = arg_log;
    if (o.log_path.empty()) {
        const char *e = std::getenv("BANANOS_DOS_LOG");
        if (e && *e) o.log_path = e;
        else if (fs::exists("/data/banana/logs")) o.log_path = "/data/banana/logs/bananos-dos/bananos-dos.log";
    }
    g_log.open(o.log_path);
    g_log.line("BananOS-DOS 1.0.1 / inode dedup / adaptive presentation");

    if (arg_core.empty()) {
        const char *e = std::getenv("BANANOS_DOS_CORE");
        if (e && *e) arg_core = e;
    }
    if (arg_core.empty()) {
        for (const std::string &cand : {o.data_dir + "/lib/dosbox_pure_libretro.so",
                                        std::string("/usr/lib/libretro/dosbox_pure_libretro.so"),
                                        std::string("dosbox_pure_libretro.so")}) {
            if (file_exists(cand)) { arg_core = cand; break; }
        }
    }
    if (arg_core.empty()) {
        g_log.line("bananos-dos: dosbox_pure_libretro.so not found (put it in %s/lib/)", o.data_dir.c_str());
        return 1;
    }
    o.core_path = arg_core;

    // No SA_RESTART: poll() returns EINTR so the loop sees g_quit promptly.
    struct sigaction sa{};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    for (int sig : {SIGINT, SIGTERM, SIGHUP, SIGUSR1}) ::sigaction(sig, &sa, nullptr);

    // Display and input come up before the core so the game picker can run without one.
    KmsDisplay disp;
    InputDev in;
    if (!o.headless) {
        std::string derr;
        if (!disp.open(derr)) {
            g_log.line("bananos-dos: display: %s", derr.c_str());
            return 1;
        }
        std::string ierr;
        if (!in.open_pad(ierr)) g_log.line("bananos-dos: input: %s", ierr.c_str());
        if (!in.open_touch(ierr)) g_log.line("bananos-dos: touch: %s", ierr.c_str());
        if (o.rom.empty()) {
            Picker picker;
            picker.scan();
            for (;;) {
                in.process_pad(picker);
                in.process_touch(picker);
                if (g_quit) { disp.close(); return 0; }
                if (picker.accepted || picker.quit) break;
                Canvas top{disp.back(0), disp.width(0), disp.height(0), disp.width(0) / kCanvasW};
                Canvas bottom{disp.back(1), disp.width(1), disp.height(1), disp.width(1) / kCanvasW};
                picker.draw(top, bottom);
                disp.present();
                ::usleep(8000); // ~60 Hz redraw; keeps the picker from spinning hot
            }
            if (!picker.accepted) { disp.close(); return 0; }
            o.rom = picker.chosen();
            g_log.line("bananos-dos: picker chose %s", o.rom.c_str());
        }
    }

    std::error_code ec;
    fs::create_directories(o.data_dir, ec);
    fs::create_directories(o.states_root, ec);
    fs::create_directories(o.screenshots, ec);
    g_fe.system_dir = o.data_dir;
    g_fe.core_assets = o.data_dir;
    g_fe.content_dir = fs::path(o.rom).parent_path().string();
    if (g_fe.content_dir.empty()) g_fe.content_dir = ".";
    if (fs::exists("/data")) {
        o.save_dir = "/data/saves";
        fs::create_directories(o.save_dir, ec);
    } else {
        o.save_dir = o.data_dir + "/saves";
        fs::create_directories(o.save_dir, ec);
    }
    g_fe.save_dir = o.save_dir;
    g_fe.audio_enabled = !o.no_audio;

    // Core options: our defaults, then bananos-dos.conf.
    g_fe.vars["dosbox_pure_audiorate"] = "44100";
    g_fe.vars["dosbox_pure_force60fps"] = "true";
    for (const char *bank : {"User.sf2", "Pocket.sf2"}) {
        if (fs::is_regular_file(fs::path(o.data_dir) / bank, ec)) {
            g_fe.vars["dosbox_pure_midi"] = bank;
            break;
        }
    }
    read_conf(o.data_dir + "/bananos-dos.conf", g_fe.vars);

    g_log.line("1.0.1: MIDI=%s force60fps=%s",
               g_fe.vars.count("dosbox_pure_midi") ? g_fe.vars.at("dosbox_pure_midi").c_str() : "default",
               g_fe.vars.at("dosbox_pure_force60fps").c_str());
    CoreLib core;
    std::string lerr;
    if (!core.load(o.core_path, lerr)) {
        g_log.line("bananos-dos: core: %s", lerr.c_str());
        return 1;
    }
    core.set_environment(core_environment);
    core.set_video_refresh(core_video);
    core.set_audio_sample(core_audio_sample);
    core.set_audio_sample_batch(core_audio_batch);
    core.set_input_poll(core_input_poll);
    core.set_input_state(core_input_state);
    core.init();
    struct retro_system_info si{};
    core.get_system_info(&si);
    g_log.line("bananos-dos: core %s %s (libretro api %u) %s", si.library_name ? si.library_name : "?",
               si.library_version ? si.library_version : "?", core.api_version(), o.core_path.c_str());
    core.set_controller_port_device(0, RETRO_DEVICE_JOYPAD);

    AlsaOut audio;
    if (!o.no_audio) {
        std::string aerr;
        if (audio.open(aerr, 15, 100)) {
            g_fe.audio = &audio;
            g_log.line("bananos-dos: audio on (44.1 kHz S16 stereo)");
        } else {
            g_log.line("bananos-dos: audio not open yet, will keep retrying: %s", aerr.c_str());
        }
    }
    {
        const std::string gov = read_small_file("/sys/devices/system/cpu/cpufreq/policy0/scaling_governor");
        if (!gov.empty()) g_log.line("bananos-dos: cpu governor %s", gov.c_str());
    }

    struct retro_game_info gi{};
    gi.path = o.rom.c_str();
    if (!core.load_game(&gi)) {
        g_log.line("bananos-dos: cannot load %s", o.rom.c_str());
        core.deinit();
        core.close();
        audio.close();
        disp.close();
        return 1;
    }
    if (!g_fe.pixfmt_ok) g_log.line("bananos-dos: warning: core did not take XRGB8888");
    struct retro_system_av_info av{};
    core.get_system_av_info(&av);
    g_fe.fps = av.timing.fps > 1.0 ? av.timing.fps : 60.0;
    g_log.line("bananos-dos: started %s (fps=%.2f, sample rate %.0f Hz, save dir %s)", o.rom.c_str(),
               g_fe.fps, av.timing.sample_rate, o.save_dir.c_str());

    if (o.headless) {
        for (int i = 0; i < o.frames; ++i) core.run();
        g_log.line("bananos-dos: headless frames=%d video=%dx%d audio_frames=%llu", o.frames, g_fe.fw, g_fe.fh,
                   (unsigned long long)g_fe.audio_frames);
        core.unload_game();
        core.deinit();
        core.close();
        return 0;
    }

    App app(o, core);
    app.set_display(&disp);
    double next = now_sec();
    const double t_start = next;
    uint64_t last_frames = 0;
    double last_t = t_start;
    unsigned skipped = 0, presented = 0;
    bool previous_skip = false;
    double audio_retry_t = 0;
    int audio_retry_fails = 0;

    while (!g_quit) {
        in.process_pad(app);
        in.process_touch(app);
        if (app.quit) break;

        const double t = now_sec();
        if (t >= next) {
            const double r0 = now_sec();
            core.run();
            app.after_run();
            ++app.frames;
            const double r1 = now_sec();
            if (app.fast_forward) {
                for (int k = 0; k < 3; ++k) {
                    core.run();
                    app.after_run();
                    ++app.frames;
                }
            }
            const double w0 = now_sec();
            // Catch up after a missed deadline. Do not drop core steps or audio.
            // Keep at least every second presentation for touch feedback.
            const double period = 1.0 / std::max(1.0, g_fe.fps);
            const bool skip = !previous_skip && !app.fast_forward &&
                              w0 >= next + period && w0 < next + 0.1;
            previous_skip = skip;
            double w1 = w0;
            if (skip) {
                ++skipped;
            } else {
                ++presented;
                Canvas top{disp.back(0), disp.width(0), disp.height(0), disp.width(0) / kCanvasW};
                if (g_fe.fw > 0 && g_fe.fh > 0 && !g_fe.frame.empty()) draw_frame_xrgb(top, g_fe.frame.data(), g_fe.fw, g_fe.fh);
                else fill_phys(top, 0, 0, top.w, top.h, 0);
                Canvas bottom{disp.back(1), disp.width(1), disp.height(1), disp.width(1) / kCanvasW};
                app.draw_bottom(bottom, disp.back_index(1));
                w1 = now_sec();
                disp.present();
            }
            const double w2 = now_sec();
            app.update_fps();

            if (!o.no_audio && !g_fe.audio && t - audio_retry_t >= 1.0) {
                audio_retry_t = t;
                std::string aerr;
                if (audio.open(aerr, 1, 0)) {
                    g_fe.audio = &audio;
                    g_log.line("bananos-dos: audio on (sound card became free)");
                } else if (++audio_retry_fails == 1 || audio_retry_fails % 30 == 0) {
                    g_log.line("bananos-dos: audio still unavailable (try %d): %s", audio_retry_fails, aerr.c_str());
                }
            }

            if (t - t_start > 10.0 && app.frames - last_frames >= 400) {
                const double avg = last_t > 0 ? (double)(app.frames - last_frames) / (t - last_t) : 0.0;
                g_log.line("1.0.1: interval=%.2fs presented=%u catchup=%u", t-last_t, presented, skipped);
                presented = skipped = 0;
                last_frames = app.frames;
                last_t = t;
                g_log.line("bananos-dos: t=%.0fs fps=%.2f avg=%.2f: run=%.1f draw=%.1f submit=%.1f audio=%llu drop=%llu",
                           t - t_start, app.fps, avg, (r1 - r0) * 1000.0, (w1 - w0) * 1000.0, (w2 - w1) * 1000.0,
                           (unsigned long long)g_fe.audio_frames, (unsigned long long)audio.dropped());
            }
            const double cur_fps = g_fe.fps > 1.0 ? g_fe.fps : 60.0;
            next += 1.0 / cur_fps;
            if (next < t - 0.10) next = t + 1.0 / cur_fps; // after a sleep/wake gap
        } else {
            const int timeout_ms = (int)std::clamp(std::ceil((next - t) * 1000.0), 0.0, 20.0);
            struct pollfd pf[2];
            int nf = 0;
            if (in.pad_fd >= 0) { pf[nf].fd = in.pad_fd; pf[nf].events = POLLIN; pf[nf].revents = 0; ++nf; }
            if (in.touch_fd >= 0) { pf[nf].fd = in.touch_fd; pf[nf].events = POLLIN; pf[nf].revents = 0; ++nf; }
            ::poll(pf, nf, std::max(timeout_ms, 0));
        }
    }

    if (audio.dropped())
        g_log.line("bananos-dos: audio dropped %llu frames (writer fell behind)", (unsigned long long)audio.dropped());
    g_fe.audio = nullptr;
    audio.close();
    core.unload_game();
    core.deinit();
    core.close();
    disp.close();
    g_log.line("bananos-dos: exit (%llu frames)", (unsigned long long)app.frames);
    return 0;
}
