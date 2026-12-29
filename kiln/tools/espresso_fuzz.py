#!/usr/bin/env python3
# PocketKiln - checks the Espresso recompiler with random programs: the C it writes against qemu-ppc (integers, compares,
# loads and stores, doubles and singles). usage: espresso_fuzz.py <kiln-recomp-espresso> <runtimecafe dir> <seed>
# SPDX-License-Identifier: MIT
#
# A raw ELF for qemu and an RPL for the recompiler hold the same code: each program loads r3-r12 and f1-f8, runs a few
# random instructions, and stores everything.
import random,struct,subprocess,sys,os
import tempfile
REC,INC=map(os.path.abspath,sys.argv[1:3]); seed=int(sys.argv[3]); random.seed(seed); D=tempfile.mkdtemp(prefix='espfuzz')
T=0x02000000; DA=0x10000000; NP=300; NI=14
def x31(xo,d,a,b,rc=0): return 31<<26|d<<21|a<<16|b<<11|xo<<1|rc
G=lambda: random.randint(3,12)
Fp=lambda: random.randint(1,8)
def ri():
    k=random.random()
    if k<.62:
        c=random.choice
        t=random.randint(0,9)
        if t==0: return c([7,8,12,13,14,15])<<26|G()<<21|G()<<16|random.getrandbits(16)
        if t==1: return c([24,25,26,27,28,29])<<26|G()<<21|G()<<16|random.getrandbits(16)
        if t==2: return c([10,11])<<26|random.randint(0,7)<<23|G()<<16|random.getrandbits(16)
        if t==3: return c([20,21,23])<<26|G()<<21|G()<<16|G()<<11|random.getrandbits(11)
        if t==4: return x31(c([266,40,10,8,138,136,235,75,11]),G(),G(),G(),random.getrandbits(1))
        if t==5: return x31(c([202,234,200,232,104]),G(),G(),0,random.getrandbits(1))
        if t==6: return x31(c([444,28,60,124,284,316,412,476,24,536,792,824]),G(),G(),G(),random.getrandbits(1))
        if t==7: return x31(c([954,922,26]),G(),G(),0,random.getrandbits(1))
        if t==8: return 19<<26|random.getrandbits(5)<<21|random.getrandbits(5)<<16|random.getrandbits(5)<<11|c([33,129,193,225,257,289,417,449])<<1
        return x31(c([0,32]),random.randint(0,7)<<2,G(),G()) if random.random()<.6 else x31(19,G(),0,0)
    if k<.82:
        c=random.choice; op=c([59,63]); xo=c([18,20,21,25,28,29,30,31]); a,b,cc=Fp(),Fp(),Fp()
        if xo in(18,20,21): cc=0
        if xo==25: b=0
        r=random.random()
        if r<.75: return op<<26|Fp()<<21|a<<16|b<<11|cc<<6|xo<<1
        if r<.9: return 63<<26|Fp()<<21|b<<11|c([12,40,72,136,264])<<1
        if r<.95: return 63<<26|Fp()<<21|a<<16|b<<11|cc<<6|23<<1
        return 63<<26|random.randint(0,7)<<23|a<<16|b<<11|c([0,32])<<1
    # memory through r2 (data area)
    off=random.randrange(256,480,8)+random.choice([0,0,0,1,2,4])
    op=random.choice([32,34,40,42,36,38,44,48,50,52,54])
    return op<<26|(Fp() if op>=48 else G())<<21|2<<16|off
def blob(progs):
    code=[]; starts=[]
    for p,(insns) in enumerate(progs):
        starts.append(T+4*len(code)); base=DA+1024*p
        code+=[15<<26|2<<21|(base>>16),24<<26|2<<21|2<<16|(base&0xffff)]
        code+=[32<<26|r<<21|2<<16|4*r for r in range(3,13)]+[50<<26|f<<21|2<<16|(64+8*f) for f in range(1,9)]
        code+=[x31(144,3,0,0)|0xff<<12,12<<26|0<<21|3<<16|0xffff]    # cr from r3, ca from it
        code+=insns
        code+=[36<<26|r<<21|2<<16|(512+4*r) for r in range(3,13)]+[54<<26|f<<21|2<<16|(576+8*f) for f in range(1,9)]
        code+=[x31(19,3,0,0),36<<26|3<<21|2<<16|512, x31(202,4,3,0)&~0 ,36<<26|4<<21|2<<16|516, 0x4e800020]
    return code,starts
FV=[1e-40,-3e-39,1e-46,1e300,0.0,-0.0,1.0,-1.0,0.5,3.0,1e10,-2.5e-5,123456.789,2147483648.0,-2147483649.0,7.25,1/3.]
def data():
    b=bytearray(1024)
    for i in range(0,64,4): struct.pack_into('>I',b,i,random.choice([random.getrandbits(32),random.getrandbits(5),0,0xffffffff,0x80000000,0x7fffffff]))
    for f in range(1,9): struct.pack_into('>d',b,64+8*f,random.choice(FV+[random.uniform(-1e4,1e4)]*8))
    for i in range(256,512,4):
        struct.pack_into('>I',b,i,random.choice([random.getrandbits(32),struct.unpack('>I',struct.pack('>f',random.uniform(-99,99)))[0],0xff000000|random.getrandbits(24)]))
    return bytes(b)
progs=[[ri() for _ in range(NI)] for _ in range(NP)]; code,starts=blob(progs); dat=b''.join(data() for _ in range(NP))
# main for qemu: call each, write, exit
main=[]; 
for s in starts:
    at=T+4*(len(code)+len(main)); main.append(18<<26|((s-at)&0x3fffffc)|1)
main+=[14<<26|0<<21|4,14<<26|3<<21|1,15<<26|4<<21|(DA>>16),15<<26|5<<21|(len(dat)>>16),24<<26|5<<21|5<<16|(len(dat)&0xffff),17<<26|2,14<<26|0<<21|1,14<<26|3<<21|0,17<<26|2]
cb=struct.pack('>%dI'%len(code+main),*(code+main)); entry=T+4*len(code)
eh=b'\x7fELF\1\2\1'+bytes(9)+struct.pack('>HHIIIIIHHHHHH',2,20,1,entry,52,0,0,52,32,2,40,0,0)
o1=0x10000; o2=(o1+len(cb)+0xffff)&~0xffff
ph=struct.pack('>8I',1,o1,T,T,len(cb),len(cb),5,0x10000)+struct.pack('>8I',1,o2,DA,DA,len(dat),len(dat),6,0x10000)
f=(eh+ph).ljust(o1,b'\0')+cb; f=f.ljust(o2,b'\0')+dat; open(D+'/t.elf','wb').write(f); os.chmod(D+'/t.elf',0o755)
q=subprocess.run(['qemu-ppc','-cpu','750','./t.elf'],cwd=D,capture_output=True); 
if len(q.stdout)!=len(dat): print('qemu',q.returncode,len(q.stdout),q.stderr[:300]); sys.exit(1)
# an RPL for the recompiler
cb2=struct.pack('>%dI'%len(code),*code); names=b'\0.text\0.exp\0.str\0'
ex=struct.pack('>II',len(starts),0)+b''.join(struct.pack('>II',s,8+8*len(starts)+6*i) for i,s in enumerate(starts))+b''.join(b'p%04d\0'%i for i in range(len(starts)))
secs=[(1,1,6,T,cb2),(7,0x80000001,2,0xc0000000,ex),(12,3,0,0,names)]; body=b''; hd=[bytes(40)]; pos=52
for n,t,fl,va,b in secs: hd.append(struct.pack('>10I',n,t,fl,va,pos+len(body),len(b),0,0,4,0)); body+=b
rp=b'\x7fELF\1\2\1\xca\xfe'+bytes(7)+struct.pack('>HHIIIIIHHHHHH',0xfe01,20,1,starts[0],0,pos+len(body),0,52,0,0,40,4,3)+body+b''.join(hd)
open(D+'/t.rpl','wb').write(rp); r=subprocess.run([REC,D+'/t.rpl',D],capture_output=True,text=True)
if r.returncode or 'not translated' in r.stdout: print(r.stdout,r.stderr); sys.exit(1)
open(D+'/m.c','w').write('''#include "esp_rt.h"
#include <stdio.h>
#include <sys/mman.h>
#include <stdlib.h>
#include <math.h>
uint8_t* ESPMEM; void esp_call(ESP*c,uint32_t a){} void esp_trap(ESP*c,uint32_t a){} void esp_syscall(ESP*c,uint32_t a){} void esp_unimpl(ESP*c,uint32_t a,const char*w){puts(w);exit(3);}
uint64_t esp_mftb(void){return 0;} uint32_t esp_mfspr(ESP*c,uint32_t s,uint32_t a){return 0;} void esp_mtspr(ESP*c,uint32_t s,uint32_t v,uint32_t a){} uint32_t esp_lwarx(ESP*c,uint32_t a){return 0;} int esp_stwcx(ESP*c,uint32_t a,uint32_t v){return 1;}
void esp_psq_l(ESP*c,int f,uint32_t a,int o,int g){} void esp_psq_st(ESP*c,int f,uint32_t a,int o,int g){} double esp_fres(double b){return 1/b;} double esp_frsqrte(double b){return 1/sqrt(b);}
int main(){ESPMEM=mmap(0,1ull<<32,3,MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE,-1,0);FILE*f=fopen("dat","rb");size_t n=fread(ESPMEM+0x10000000,1,%d,f);fclose(f);
for(unsigned i=0;i<esp_table_n;i++){ESP c={0};esp_table[i].fn(&c);} fwrite(ESPMEM+0x10000000,1,n,stdout);}'''%len(dat)); open(D+'/dat','wb').write(dat)
r=subprocess.run('clang -O2 -fno-strict-aliasing -ffp-contract=off -w -I"'+INC+'" m.c esp_*.c -lm -o t && ./t',shell=True,cwd=D,capture_output=True)
if len(r.stdout)!=len(dat): print('host',r.returncode,r.stderr[:500]); sys.exit(1)
nan=lambda v:v!=v; bad=0
for p in range(NP):
    A,B=q.stdout[p*1024:p*1024+1024],r.stdout[p*1024:p*1024+1024]
    if A==B: continue
    d=[]
    for o in range(0,1024,4):
        if A[o:o+4]!=B[o:o+4]:
            if o>=576 and o<656:
                o8=o&~7; u,v=struct.unpack('>d',A[o8:o8+8])[0],struct.unpack('>d',B[o8:o8+8])[0]
                if nan(u) and nan(v): continue
                if A[o8:o8+4]==bytes(4) and B[o8:o8+4]==bytes.fromhex('fff80000') and A[o8+4:o8+8]==B[o8+4:o8+8]: continue   # fctiw's undefined half
            d.append((o,A[o:o+4].hex(),B[o:o+4].hex()))
    if d: bad+=1; print('prog',p,d[:4],[hex(i) for i in progs[p]]) if bad<4 else 0
print('seed',seed,'programs',NP,'different',bad)
sys.exit(1 if bad else 0)
