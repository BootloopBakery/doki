from pathlib import Path
import subprocess as sp, shlex, re, hashlib, os
os.chdir(Path(__file__).resolve().parent)
def cmd(*args, **kw):
    return sp.check_output(args,**kw)
def unpack(which):
    return shlex.split(cmd('unpack_bootimg','--boot_img',which+'/vendor_boot.img','--out',which+'/vboot','--format=mkbootimg').decode().replace(which+'/vboot/','vboot/'))
def parse(c):
    pos=0
    while True:
        assert c[pos:pos+6]==b"070701"
        header=c[pos:pos+110]
        n=int(header[94:102],16)
        name=c[pos+110:pos+109+n].decode()
        size=int(header[54:62],16)
        start=(pos+110+n+3)&~3
        end=(start+size+3)&~3
        yield name,pos,start,end,c[start:start+size]
        pos=end
        if name=="TRAILER!!!":break
    assert not any(c[pos:])
ko='lib/modules/mediatek_drm.ko'
before=unpack("before")
c=cmd('lz4','-dc','before/vboot/vendor_ramdisk00')
rows=list(parse(c))
[(name,pos,start,end,old)] = [r for r in rows if r[0]==ko]
assert hashlib.sha256(old).hexdigest()=='d0ed2f62a037fd5c6456b15a978e8053433b592de9b8bc8ae3ad5b2f5e806ea2'
Path('before/mediatek_drm.ko').write_bytes(old)
def crcs(which):
    return sorted(cmd('/usr/sbin/modprobe','--show-modversions',which+'/mediatek_drm.ko').splitlines())
print(len(rows), 'entries',len(crcs('before')),'symbol versions')
if not Path('new/mediatek_drm.ko').exists():quit()
new=Path('new/mediatek_drm.ko').read_bytes()
assert new != old and len(crcs("before"))==420 and crcs('before')==crcs('new')
print('All CRCs match')
newcpio=c[:pos+54]+('%08x'%len(new)).encode()+c[pos+62:start]+new+bytes((-len(new))%4)+c[end:]
newcpio+=bytes((-len(newcpio))%512)
ramdisk=Path('ramdisk.lz4')
ramdisk.write_bytes(cmd('lz4','-l','-12','-c',input=newcpio))
args=[arg.replace('vboot/','before/vboot/') if arg.startswith("vboot/") else arg for arg in before]
args[args.index('--vendor_ramdisk_fragment')+1]=str(ramdisk)
out='new/vendor_boot.img'
cmd('mkbootimg',*args,'--vendor_boot',out)
info=cmd('avbtool','info_image','--image','before/vendor_boot.img').decode()
salt=re.search(r'Salt:\s+([0-9a-f]+)',info)[1]
prop=re.search(r"Prop: (\S+) -> '(.+)'",info)
cmd('avbtool','add_hash_footer','--image',out,'--partition_size','67108864','--partition_name','vendor_boot','--hash_algorithm','sha256','--salt',salt,'--prop',prop[1]+':'+prop[2])
print(cmd('avbtool','verify_image','--image',out).decode())
assert unpack('new')==before
for f in ['dtb','bootconfig']:
    assert Path('before/vboot',f).read_bytes()==Path('new/vboot',f).read_bytes()
checked=cmd('lz4','-dc','new/vboot/vendor_ramdisk00')
assert checked==newcpio
newrows=list(parse(checked))
assert len(rows)==len(newrows)
for (f,p,s,e,data),(g,q,u,v,actual) in zip(rows,newrows):
    assert f==g and (new if f==ko else data)==actual
    assert c[p:p+54]==checked[q:q+54] and c[p+62:s]==checked[q+62:u]
print('Only mediatek_drm.ko changed. DTB, bootconfig, header options and all other entries match.')
