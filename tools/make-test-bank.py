"""Original procedural instrument bank for DOSBox Pure's TinySoundFont. No songs or external samples."""
from struct import pack
import math,random,sys
P=lambda fmt,*v:pack('<'+fmt,*v)
def chunk(tag,data):
    return tag.encode()+P('I',len(data))+data+b'\0'*(len(data)%2)
def group(tag,data):
    return chunk('LIST',tag.encode()+data)
info=group('INFO',chunk('ifil',P('HH',2,1))+chunk('isng',b'EMU8000\0')+chunk('INAM',b'Pocket Synth\0\0'))
smpl=bytearray()
shdr=bytearray()
def sample(name,values,rate,key):
    pos=len(smpl)//2
    end=pos+len(values)
    smpl.extend(P(str(len(values))+'h',*(round(max(-1,min(1,v))*13000) for v in values))+bytes(92))
    shdr.extend(P('20sIIIIIBbHH',name.encode(),pos,end,pos+128,end-128,rate,key,0,0,1))
gen=lambda op,v:P('Hh',op,v)
bag=lambda n:P('HH',n,0)
ph=pb=pg=ins=ib=ig=b''
for i in range(129):
    name='Voice%d'%i
    ph+=P('20sHHHIII',name.encode(),i%128,128 if i==128 else 0,i,0,0,0)
    pb+=bag(i)
    pg+=gen(41,i)
    ins+=P('20sH',name.encode(),len(ib)//4)
    if i==128:break
    family=i//8
    harmonics=[5,3,7,6,4,8,6,9,7,3,8,5,4,3,4,2][family]
    coefs=[(0.07 if k%2==0 and family in (6,8,10) else 1)/k**(1+(i%8)*.15) for k in range(1,harmonics+1)]
    sample(name,[sum(a*math.sin(2*math.pi*x*k/128) for k,a in enumerate(coefs,1))/sum(coefs) for x in range(640)],28160,57)
    ib+=bag(len(ig)//4)
    ig+=gen(34,-4800 if family in (5,6,11) else -10000)
    if family in (0,1,3,4,12,14,15):
        ig+=gen(36,1200 if family==0 else -600)+gen(37,840)
    ig+=gen(38,-3500)+gen(54,1)+gen(53,i)
rng=random.Random(42)
for k in range(27,88):
    tone=.96 if k in (35,36,41,43,45,47,48,50) else .04 if k>=42 else .34
    freq=60 if k in (35,36) else 140+7*(k-35)
    sample('Drum%d'%k,[(tone*math.sin(2*math.pi*freq*x/22050)+ (1-tone)*rng.uniform(-1,1))*math.exp(-x/(500 if k in (42,44) else 1500)) for x in range(8200)],22050,k)
    ib+=bag(len(ig)//4)
    ig+=gen(43,k*257)+gen(38,-1300)+gen(53,128+k-27)
ph+=P('20sHHHIII',b'EOP',0,0,129,0,0,0)
ins+=P('20sH',b'EOI',len(ib)//4)
pd=group('pdta',b''.join(chunk(t,b) for t,b in [
('phdr',ph),('pbag',pb+bag(129)),('pmod',bytes(10)),('pgen',pg+bytes(4)),
('inst',ins),('ibag',ib+bag(len(ig)//4)),('imod',bytes(10)),('igen',ig+bytes(4)),('shdr',shdr+bytes(46))]))
open(sys.argv[1],'wb').write(chunk('RIFF',b'sfbk'+info+group('sdta',chunk('smpl',smpl))+pd))
