"""1.0 集成测试。无需安装 ZBrush，需先运行 build.ps1。"""
import os
import re
import hashlib
import shutil
import sys
import tempfile
from pathlib import Path
from test_decimate import KMDEC, KMDEC_GUI, run_cmd, zvr, write_grid_obj, write_quad_goz, parse_timing, parse_goz_chunks

def fields(log):
    return dict(re.findall(r'(\w+)=([^ \r\n]+)', log))

def main(d):
    cli=Path(KMDEC)
    worker=Path(sys.argv[1] if len(sys.argv)>1 else KMDEC_GUI)
    def call(src,dst,*options,fail=False,env=None):
        code,log=run_cmd([str(cli),str(src),str(dst),*map(str,options)],env)
        assert code==2 if fail else code==0, log
        return fields(log),log
    def job(values,ok=True):
        path=d/'job.zvr'
        path.write_bytes(zvr(values))
        for f in ['status.txt','out.GoZ','note.txt']:
            (d/f).unlink(missing_ok=True)
        code,log=run_cmd([str(worker),str(path)])
        status=(d/'status.txt').read_text()
        last=(d/'log.txt').read_text('utf-8').splitlines()[-1]
        assert (code,status)==((0,'1') if ok else (2,'9')), (log,last)
        return fields(last)
    assert run_cmd([str(cli),'--version'])[1].strip()=='KMDecimate 1.0.0'
    a=d/'input.obj'
    out=d/'out.obj'
    write_grid_obj(a,52)
    info,_=call(a,out,'--percent',5,'--surface-mm',0.002,'--mm-per-unit',2)
    assert float(info['surface_mm'])<=0.002 and int(info['attempts'])>1,info
    print('PASS surface control',info['attempts'],info['surface_mm'],info['out_tris'])
    # A very small tolerance falls back to the input, never an unchecked mesh.
    strict,_=call(a,out,'--surface-mm',1e-15)
    assert int(strict['out_tris'])==int(strict['in_tris']) and float(strict['surface_mm'])==0,strict
    for args in [('--mm-per-unit',0),('--lod','30,10','--surface-mm',1),('--lod','10,'),('--cache','x.obj')]:
        call(a,out,*args,fail=True)
    call(a,a,fail=True)
    same=d/'out_lod1.obj'
    shutil.copyfile(a,same)
    call(same,out,'--lod','30,20',fail=True)
    assert same.read_bytes()==a.read_bytes()
    print('PASS stringent fallback, units, conflicting modes and output collision')
    wall=d/'walls.obj'
    wall.write_text('v 0 0 0\nv 1 0 0\nv 0 1 0\nv 0 0 .01\nv 1 0 .01\nv 0 1 .01\nf 1 2 3\nf 4 6 5\n')
    for scale,expected in [(1,6),(3,0)]:
        info,_=call(wall,out,'--wall-mm',0.02,'--mm-per-unit',scale)
        assert int(info['thin_vertices'])==expected,info
    print('PASS wall mm threshold respects unit calibration')
    defect=d/'check.obj'
    defect.write_text('v 0 0 0\nv 1 0 0\nv 0 1 0\nv 2 0 0\nf 1 2 3\nf 1 3 2\nf 1 2 4\n')
    info,_=call(defect,out,'--repair',1,'--percent',100)
    assert info['removed_bad']=='2' and info['out_tris']=='1' and info['out_duplicate']=='0',info
    print('PASS conservative repair and before/after audit')
    reference=None
    for gpu,simd in [(0,0),(0,1),(1,1)]:
        info,_=call(a,out,'--threads',1,'--contour',1,'--simd',simd,'--gpu',gpu)
        data=out.read_bytes()
        if reference is None: reference=data
        assert data==reference,info
        print('PASS identical contour output',info['contour'])
    cache=d/'sequence.kmc'
    src=d/'in.GoZ'
    target=d/'levels.GoZ'
    write_quad_goz(str(src),60,60,with_mask=True,with_uv_seam=True)
    args=['--lod','60,35,15','--cache',cache,'--uv',10]
    for hit in (0,1):
        info,_=call(src,target,*args)
        assert int(info['cache_hit'])==hit and int(info['lod_levels'])==3,info
        current=[(d/n).read_bytes() for n in ['levels_lod1.GoZ','levels_lod2.GoZ','levels.GoZ']]
        if not hit: levels=current
        assert current==levels
    print('PASS progressive cache path through CLI, three identical outputs')
    values=[2,20,1,0,8,111,987,0,1,1,0,0,0,0,0,1,0,0,0,0,0,0,0,0,0,0,0,1]
    for hit in (0,1):
        v=values.copy()
        v[21]=3
        result=job(v)
        assert int(result['cache_hit'])==hit and result['lod_levels']=='3'
        assert len(list((d/'LOD').glob('*/*.GoZ')))==3*(hit+1)
    print('PASS ZBrush worker LOD + cache')
    v=values.copy()
    v[17]=0.01
    v[21]=3
    job(v,False)
    job(values[:-1],False)
    v=values.copy()
    v[19]=1
    assert 'out_nonmanifold' in job(v)
    text=['KMDEC1',str(src),str(d/'out.GoZ'),20,1,0,8,'END',0,0,0,0,0,1,1,0,*v[15:]]
    (d/'job.txt').write_text('\n'.join(map(str,text))+'\n',encoding='ascii')
    assert 'out_nonmanifold' in job([])
    (d/'job.txt').unlink()
    print('PASS 28-field worker, text fallback and invalid requests')
    v=values.copy()
    v[22:]=[1,0,2,6000,54321,1]
    job(v)
    assert not (d/'out.GoZ').exists()
    v[23]=1; v[27]=3
    job(v)
    assert not (d/'out.GoZ').exists()
    v[22]=2
    job(v,False) # unordered
    v[23]=0; v[27]=1
    v[26]+=1
    job(v,False) # stale plan
    v[26]-=1
    orig=src.read_bytes()
    write_quad_goz(str(src),40,40)
    job(v,False) # geometry changed
    src.write_bytes(orig)
    first=job(v)
    v[23]=1; v[27]=3
    second=job(v)
    counts=[int(x['target']) for x in (first,second)]
    assert sum(counts)==6000 and counts[1]>counts[0]*2,counts
    assert all(abs(int(x['out_tris'])-int(x['target']))<=1 for x in (first,second)),(first,second)
    print('PASS smart batch allocation, order, stale job and geometry guards',counts)
    bad=d/'bad.obj'
    bad.write_text('v nan 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n')
    call(bad,out,fail=True)
    print('PASS reject non-finite mesh')

if __name__=='__main__':
    with tempfile.TemporaryDirectory(prefix='kmd-release-') as tmp:
        main(Path(tmp))
