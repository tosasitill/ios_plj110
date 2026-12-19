#!/usr/bin/env python3
"""Disassemble one function of a 24A446 donor fileset image (default AppleImage4).

Usage: python3 -I plj110/xnu/ios27/img4-audit.py 0xfffffff008fe2b54 [more addresses]

Reads .local/apple/ios27-24A446/kernelcache.macho, resolves adrp/add string and
call targets through plj110/out/ios27-xnu-kext-r1/XnuPrelink/kc_image.py, and prints
an annotated listing. Read-only; no device access.
"""
import sys, struct, bisect
sys.path.insert(0,'plj110/out/ios27-xnu-kext-r1/XnuPrelink')
import kc_image
from capstone import Cs, CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN
data=open('.local/apple/ios27-24A446/kernelcache.macho','rb').read()
top=kc_image.Image(data); va0,fo0=top.entries['com.apple.security.AppleImage4']
img=kc_image.Image(data,at=fo0)
starts=sorted(img.function_starts())
md=Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)
md.detail=True
def u64(value):
    return value & 0xFFFFFFFFFFFFFFFF

def func_range(fn):
    i=bisect.bisect_left(starts,fn)
    end=starts[i+1] if i+1<len(starts) else fn+0x400
    return fn,end
def dump(fn, maxn=400):
    a,b=func_range(fn)
    code=img.read(a,b-a)
    print(f'--- function {a:#x}..{b:#x} ({b-a:#x} bytes) ---')
    pages={}
    n=0
    for ins in md.disasm(code,a):
        n+=1
        note=''
        w=ins.bytes
        word=int.from_bytes(w,'little')
        if ins.mnemonic=='adrp':
            # capstone reports the absolute page address for adrp
            pages[ins.operands[0].reg] = (u64(ins.operands[1].imm), ins.address)
        elif ins.mnemonic=='add' and ins.operands[0].type==1 and ins.operands[1].reg in pages and ins.operands[2].type==2:
            tgt=u64(pages[ins.operands[1].reg][0]+ins.operands[2].imm)
            s=img.cstring(tgt)
            note=f'  ; -> {tgt:#x}' + (f' "{s}"' if s else '')
            pages.pop(ins.operands[1].reg,None)
        elif ins.mnemonic=='bl':
            tgt=u64(ins.operands[0].imm)
            note=f'  ; call {tgt:#x}'
        elif ins.mnemonic=='b' and ins.operands[0].type==2:
            note=f'  ; branch {u64(ins.operands[0].imm):#x}'
        elif ins.mnemonic in ('cbz','cbnz','tbz','tbnz'):
            note=f'  ; -> {u64(ins.operands[-1].imm):#x}'
        print(f'{ins.address:#x}: {ins.mnemonic:8s} {ins.op_str}{note}')
        if n>maxn:
            print('...truncated'); break
if __name__=='__main__':
    for a in sys.argv[1:]:
        dump(int(a,16))
