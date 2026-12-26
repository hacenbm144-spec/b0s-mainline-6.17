# kx617: one overlay for the whole audio stack, generated from the stock S-Boot DT (sboot.dts):
#   amp i2c bus (USI10 hsi2c@10970000) + 2x CS35L41, ABOX gic + ABOX subtree, cirrus_amps, sound (rainbow-prince).
# Base-tree phandles are used raw (gpa1 = 0x11b, gpb3 = 0x34 in our 6.17 DT); overlay-local refs become labels.
import re, sys
t = open(sys.argv[1]).read().split('\n')
GPA1, GPB3 = 0x11b, 0x34
def strip(l): return re.sub(r'"[^"]*"', '', l)
def subtree(start):
    d = 0
    for k, l in enumerate(t[start:]):
        s = strip(l); d += s.count('{') - s.count('}')
        if d == 0: return t[start:start + k + 1]
def find(hdr, nth=0):
    idx = [i for i, l in enumerate(t) if l.strip() == hdr]
    return idx[nth]
blocks = {
    'gic': subtree(find('abox-gic@18cf0000 {')),
    'abox': subtree(find('abox@18c50000 {')),
    'amp40': subtree(find('cs35l41@40 {')),
    'amp41': subtree(find('cs35l41@41 {')),
    'camps': subtree(find('cirrus_amps {')),
    'sound': subtree(find('sound {')),
}
# phandles defined inside our set
inside = {}
for b in blocks.values():
    for l in b:
        m = re.search(r'phandle = <(0x[0-9a-f]+)>', l)
        if m: inside[m.group(1)] = 1
RATES = {0x8ab:1179648000,0x8aa:1179648000,0x8a0:196608000,0xe2:393216000,0xe3:24576000,0xd3:196608000,0xdb:26000000,0xd2:26000000,0xa8c:26000000}
clkids = set()
DROP = ('iommus','samsung,iommu-group','power-domains','memory-region','pinctrl-0','pinctrl-1','pinctrl-names',
        'VA-supply','VP-supply','MICBIAS1-supply','MICBIAS2-supply','MICBIAS3-supply','dmas')
REFPROPS = ('samsung,aux','sound-dai','samsung,codec','cirrus,amps','samsung,abox-gic')
def conv(lines, kind):
    out = []; skipdepth = None; d = 0
    # sound: drop whole dai-link subnodes that reference outside phandles
    bad = set()
    SKIP_LINKS = {'udma_wr_dbg0'}   # debug-only UDMA capture: 6.17 finds no valid direction for it
    if kind == 'sound':
        cur = None; dd = 0
        for i, l in enumerate(lines):
            s = strip(l)
            if dd == 1 and s.strip().endswith('{'): cur = i
            m = re.match(r'\s*sound-dai = <(0x[0-9a-f]+)', l)
            if m and m.group(1) not in inside and cur is not None: bad.add(cur)
            if dd == 1 and s.strip().endswith('{') and s.strip().split()[0] in SKIP_LINKS: bad.add(i)
            dd += s.count('{') - s.count('}')
    dd = 0; skipping = False; sd = 0
    for i, l in enumerate(lines):
        s = l.strip(); ss = strip(l)
        if skipping:
            sd += ss.count('{') - ss.count('}')
            if sd == 0: skipping = False
            dd += ss.count('{') - ss.count('}')
            continue
        if i in bad:
            # keep the slot (rainbow maps DT link order to its static link table by index)
            out.append(l); out.append(l[:len(l) - len(l.lstrip())] + '\tkx,skip;'); out.append(l[:len(l) - len(l.lstrip())] + '};')
            skipping = True; sd = ss.count('{') - ss.count('}'); dd += sd; continue
        dd += ss.count('{') - ss.count('}')
        m = re.match(r'([A-Za-z0-9,#_-]+)( =|;)', s)
        name = m.group(1) if m else None
        if name in DROP: continue
        pm = re.search(r'phandle = <(0x[0-9a-f]+)>', s)
        if pm: continue
        if name == 'clocks':
            v = re.findall(r'0x[0-9a-f]+', s); pairs = list(zip(v[0::2], v[1::2]))
            assert all(p[0] == '0x19' for p in pairs), s
            for p in pairs: clkids.add(int(p[1], 16))
            # ids 202..231 (CLK_AUD_BASE 200) are CMU_AUD clocks served by kx_cmu_aud.c in abox.ko; the rest stay dummies
            l = l[:len(l) - len(l.lstrip())] + 'clocks = ' + ', '.join(
                ('<&kx_cmu_aud %d>' % int(p[1], 16)) if 202 <= int(p[1], 16) <= 231 else ('<&kx_aclk_%x>' % int(p[1], 16))
                for p in pairs) + ';'
        elif name in REFPROPS:
            l = re.sub(r'<(0x[0-9a-f]+)', lambda mm: '<&ph_%s' % mm.group(1)[2:] if mm.group(1) in inside else mm.group(0), l)
            l = re.sub(r'(<&ph_[0-9a-f]+) (0x[0-9a-f]+) (0x[0-9a-f]+)>', lambda mm: '%s %s>, <&ph_%s>' % (mm.group(1), mm.group(2), mm.group(3)[2:]) if mm.group(3) in inside else mm.group(0), l)
            l = l.replace('cirrus,amps = <&ph_3ec 0x3ed>', 'cirrus,amps = <&ph_3ec &ph_3ed>').replace('samsung,codec = <&ph_3ed 0x3ec>', 'samsung,codec = <&ph_3ed &ph_3ec>')
        elif name == 'interrupt-parent' and kind.startswith('amp'):
            l = l.split('interrupt-parent')[0] + 'interrupt-parent = <0x%x>;' % GPA1
        elif name == 'interrupts' and kind.startswith('amp'):
            l = l.split('interrupts')[0] + 'interrupts = <0x04 0x08>;'
        elif name == 'reset-gpios':
            pin = re.findall(r'0x[0-9a-f]+', s)[1]
            l = l.split('reset-gpios')[0] + 'reset-gpios = <0x%x %s 0x00>;' % (GPB3, pin)
        # label nodes that carry a phandle in stock
        if s.endswith('{'):
            for j in range(i + 1, min(i + 60, len(lines))):
                sj = lines[j].strip()
                if sj.endswith('{') or sj == '};': break
                pm2 = re.search(r'phandle = <(0x[0-9a-f]+)>', sj)
                if pm2:
                    l = l.replace(s, 'ph_%s: %s' % (pm2.group(1)[2:], s)); break
        out.append(l)
    return out, len(bad)
o = ['/dts-v1/;', '/plugin/;', '', '&{/} {']
body = []
g, _ = conv(blocks['gic'], 'gic'); a, _ = conv(blocks['abox'], 'abox')
c, _ = conv(blocks['camps'], 'camps'); snd, nbad = conv(blocks['sound'], 'sound')
a40, _ = conv(blocks['amp40'], 'amp40'); a41, _ = conv(blocks['amp41'], 'amp41')
for c_ in sorted(c for c in clkids if not 202 <= c <= 231):
    body += ['\tkx_aclk_%x: kx-aclk-%x {' % (c_, c_), '\t\tcompatible = "fixed-clock";', '\t\t#clock-cells = <0>;',
             '\t\tclock-frequency = <%d>;' % RATES.get(c_, 24576000), '\t\tclock-output-names = "kx_aclk_%x";' % c_, '\t};']
snd[0] = snd[0].replace('sound {', 'kx-sound {')
# Children of a node created by an overlay come out in REVERSE order in the live tree, and rainbow maps
# DT link order to its static rainbow_dai[] table by index: emit the link subnodes reversed.
def _split(lines):
    head, kids, tail = [], [], []
    d = 0; cur = None
    for l in lines[1:-1]:
        ss = strip(l)
        if d == 0 and ss.strip().endswith('{'):
            cur = [l]; d += ss.count('{') - ss.count('}'); continue
        if cur is not None:
            cur.append(l); d += ss.count('{') - ss.count('}')
            if d == 0: kids.append(cur); cur = None
            continue
        (head if not kids else tail).append(l)
    return head, kids, tail
_h, _k, _t = _split(snd)
snd = [snd[0]] + _h + [x for k in reversed(_k) for x in (k + [''])] + [snd[-1]]  # base DT already has a stock /sound (EDTBO stubs) - keep ours separate
body += ['\tkx_cmu_aud: kx-cmu-aud {', '\t\tcompatible = "kx,cmu-aud";', '\t\t#clock-cells = <1>;', '\t};', '']
body += g + a + c + snd
o += body + ['};', '', '&{/soc} {',
 '\tkx_amp_i2c: i2c@10970000 {', '\t\tcompatible = "samsung,exynosautov9-hsi2c";',
 '\t\treg = <0x0 0x10970000 0x0 0xc0>;', '\t\tinterrupts = <0 0x2ad 4 0>;',
 '\t\tclocks = <&cmu_peric1 13>, <&cmu_peric1 3>;', '\t\tclock-names = "hsi2c", "hsi2c_pclk";',
 '\t\tclock-frequency = <400000>;', '\t\t#address-cells = <1>;', '\t\t#size-cells = <0>;', '\t\tstatus = "okay";']
o += ['\t' + l for l in a40] + ['\t' + l for l in a41] + ['\t};', '};', '']

for i,l in enumerate(o):
    if 'sound-dai = <' in l and '&ph_' in l:
        m=re.match(r'(\s*sound-dai = <)(.*)(>;)',l)
        toks=m.group(2).split()
        for k in range(0,len(toks),2):
            if toks[k].startswith('0x'): toks[k]='&ph_'+toks[k][2:]
        o[i]=m.group(1)+' '.join(toks)+m.group(3)
    if 'samsung,aux = <' in l:
        o[i]=re.sub(r' (0x[0-9a-f]+)>', lambda mm: '>, <&ph_%s>' % mm.group(1)[2:], l)
    if 'samsung,routing' in l:
        o[i]=l.replace(' "VTS Virtual Output", "VTS Virtual Output Mux",','')
# UAIF1 -> amps: pins GPB1 = base-DT aud_i2s1_bus (phandle 0x3c). No idle group exists in the 6.17 pinctrl,
# so "idle" reuses the bus group (pins stay in I2S mode, as the raw-write fix did).
for i,l in enumerate(o):
    if l.strip() == 'ph_2c3: abox-uaif@18c50c20 {':
        ind = l[:len(l)-len(l.lstrip())] + '\t'
        o[i+1:i+1] = [ind+'pinctrl-names = "active", "idle";', ind+'pinctrl-0 = <0x3c>;', ind+'pinctrl-1 = <0x3c>;']
        break
else:
    sys.exit('uaif1 node not found')
open('audio.dts', 'w').write('\n'.join(o))
print('lines', len(o), 'clocks', len(clkids), 'dropped sound links', nbad)
