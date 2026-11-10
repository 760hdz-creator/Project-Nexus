import sys,struct,collections
def codes(path):
    b=open(path,'rb').read()
    assert b[:8]==bytes.fromhex('00D0C0DE00D0C0DE'),b[:8].hex()
    i=8; out=[]; bad=[]
    while i+8<=len(b):
        a,v=struct.unpack('>II',b[i:i+8]); t=a>>24
        ct = t if t>=0xF0 else t&0xEE
        po = bool(t&0x10) and t<0xF0
        n=8
        if ct==0x06: n+=(v+7)//8*8
        elif ct==0x08: n+=8
        elif ct in (0xC0,0xC2,0xC4,0xF2,0xF4): n+=v*8
        elif ct==0xF6: n+=v*8
        elif ct==0x66 and ((a>>20)&0xF)==2 and 0<(a&0xFFFF)<0x8000: n+=(a&0xFFFF)*8  # goto always: embedded data
        elif ct==0xF0: out.append((ct,po,a,v,i,b[i:i+8])); i+=8; break
        elif ct in (0x00,0x02,0x04,0x20,0x22,0x24,0x26,0x28,0x2A,0x2C,0x2E,0x40,0x42,0x44,0x46,0x48,0x4A,0x4C,0x4E,
                    0x60,0x62,0x64,0x66,0x68,0x80,0x82,0x84,0x86,0x88,0x8A,0x8C,0xA0,0xA2,0xA4,0xA6,0xA8,0xAA,0xAC,0xAE,
                    0xC6,0xCC,0xCE,0xE0,0xE2): pass
        else: bad.append((i,'%08X %08X'%(a,v)))
        out.append((ct,po,a,v,i,b[i:i+n])); i+=n
    return out,b,i,bad
if __name__=='__main__':
  for p in sys.argv[1:]:
    cs,b,end,bad=codes(p)
    c=collections.Counter(('%02X'%x[0])+('p' if x[1] else '') for x in cs)
    print(p.split('/')[-1],len(cs),'codes; end at',end,'of',len(b),'last',cs[-1][5][:8].hex(),'bad',bad[:5])
    print(' ',dict(sorted(c.items())))
    cls=collections.Counter()
    for ct,po,a,v,i,raw in cs:
        if ct in (0x00,0x02,0x04,0x06,0x08,0xC2,0xC6) and not po:
            ad=0x80000000|(a&0x1FFFFFF)
            r='dol_text' if 0x80004000<=ad<0x80406000 else 'dol_data' if ad<0x805A0000 else 'dol_bss' if ad<0x805B5160 else 'mem1_heap' if ad<0x81800000 else 'other'
            cls[('%02X'%ct,r)]+=1
    print(' ',dict(sorted(cls.items())))
