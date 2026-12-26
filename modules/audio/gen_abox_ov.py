import re,sys
t=open(sys.argv[1]).read().split('\n')
sub=t[8281:9268]   # abox-gic + abox
DROP=('iommus','samsung,iommu-group','power-domains','memory-region','pinctrl-0','pinctrl-1','pinctrl-names','phandle')
RATES={0x8ab:1179648000,0x8aa:1179648000,0x8a0:196608000,0xe2:393216000,0xe3:24576000,0xd3:196608000,0xdb:26000000,0xd2:26000000}
clkids=set(); out=[]
for l in sub:
    s=l.strip()
    m=re.match(r'([a-z0-9,#_-]+)( =|;)',s)
    name=m.group(1) if m else None
    if name in DROP: continue
    if name=='samsung,abox-gic': l=l.replace('<0x9f>','<&kx_abox_gic>')
    if name=='clocks':
        v=re.findall(r'0x[0-9a-f]+',s)
        pairs=list(zip(v[0::2],v[1::2]))
        assert all(p[0]=='0x19' for p in pairs),s
        for p in pairs: clkids.add(int(p[1],16))
        l=l[:len(l)-len(l.lstrip())]+'clocks = '+', '.join('<&kx_aclk_%x>'%int(p[1],16) for p in pairs)+';'
    if s=='abox-gic@18cf0000 {': l=l.replace('abox-gic@','kx_abox_gic: abox-gic@')
    out.append(l)
hdr=['/dts-v1/;','/plugin/;','','&{/} {']
for c in sorted(clkids):
    hdr+=['\tkx_aclk_%x: kx-aclk-%x {'%(c,c),'\t\tcompatible = "fixed-clock";','\t\t#clock-cells = <0>;',
          '\t\tclock-frequency = <%d>;'%RATES.get(c,24576000),'\t\tclock-output-names = "kx_aclk_%x";'%c,'\t};']
hdr+=['']
open('abox.dts','w').write('\n'.join(hdr+out+['};',''])) 
print(len(out),sorted(hex(c) for c in clkids))
