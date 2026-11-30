from pathlib import Path
import pandas as pd, hashlib, subprocess, shlex, json, os
script=Path(__file__).resolve().parent
root=Path(os.environ.get('NANO_SIM_OUTPUT',script));root.mkdir(parents=True,exist_ok=True)
repo=Path(os.environ.get('NANO_SOURCE_REPO',Path(__file__).resolve().parents[3]))
archive=Path(os.environ.get('NANO_SOURCE_PARQUET',str(repo)+'.parquet'))
build=Path(os.environ.get('NANO_NATIVE_BUILD','/private/tmp/nano-fixes-build'))
source=root/'source'
df=pd.read_parquet(archive)
selected=df[df.path.str.startswith(('include/','src/','third_party/','contracts/','genesis/')) | df.path.eq('CMakeLists.txt')]
rows=[]
for row in selected.itertuples():
 p=Path(row.path)
 if p.is_absolute() or '..' in p.parts: raise ValueError(p)
 raw=row.content.encode('utf-8') if row.encoding=='utf-8' else bytes(row.binary_content)
 digest=hashlib.sha256(raw).hexdigest()
 assert digest==row.sha256, str(p)
 assert (repo/p).read_bytes()==raw, 'Parquet differs from source: '+str(p)
 target=source/p;target.parent.mkdir(parents=True,exist_ok=True);target.write_bytes(raw)
 rows.append({'path':str(p),'sha256':digest,'matches_repository':True})
pd.DataFrame(rows).to_parquet(root/'source-verification.parquet',index=False)
# Reuse the native build only after checking its source against the archive.
subprocess.run(['cmake','--build',str(build),'--target','nano_core','-j2'],check=True,stdout=(root/'core-build.log').open('w'),stderr=subprocess.STDOUT)
cmd=shlex.split((build/'CMakeFiles/nano-rpc-tests.dir/link.txt').read_text())
cmd[cmd.index('CMakeFiles/nano-rpc-tests.dir/tests/test_rpc.cpp.o')]=str(script/'worker.cpp')
cmd[cmd.index('-o')+1]=str(root/'worker')
cmd[1:1]=['-std=c++20','-I'+str(source/'include'),'-I'+str(source/'third_party'),'-isystem','/opt/homebrew/include']
subprocess.run(cmd,cwd=str(build),check=True)
(root/'build-provenance.json').write_text(json.dumps({'archive_sha256':hashlib.sha256(archive.read_bytes()).hexdigest(),'verified_source_files':len(rows),'core_sha256':hashlib.sha256((build/'libnano_core.a').read_bytes()).hexdigest(),'link_command':cmd},indent=2))
print('Verified and extracted',len(rows),'files; native worker linked.')
