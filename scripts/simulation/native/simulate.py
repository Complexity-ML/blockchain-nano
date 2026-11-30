"""Virtual transport only. All execution, votes, certificates and DB writes use C++."""
from pathlib import Path
import subprocess,json,time,random,heapq,resource,os,selectors,hashlib,copy
import pandas as pd
ROOT=Path(os.environ.get('NANO_SIM_OUTPUT',Path(__file__).resolve().parent));ROOT.mkdir(parents=True,exist_ok=True)
RUN=ROOT/('run-'+os.environ.get('NANO_SIM_TAG','')+time.strftime('%Y%m%d-%H%M%S')+'-'+os.environ.get('NANO_SIM_SEED','77777'));RUN.mkdir()
N=int(os.environ.get('NANO_SIM_NODES','4'));SEED=int(os.environ.get('NANO_SIM_SEED','77777'));RNG=random.Random(SEED);events=[];checks=[];seen={};nodes=[None]*N;states=[None]*N;ms=0;seq=0;queue=[];groups=[0]*N;phase='bootstrap';last_sent={}
NODE_PATHS={}
start=time.monotonic();cpu0=resource.getrusage(resource.RUSAGE_CHILDREN)
def check(name,ok,detail=''):
 checks.append(dict(phase=phase,name=name,passed=bool(ok),detail=str(detail),ms=ms))
 if not ok:raise AssertionError(name+': '+str(detail))
def launch(i):
 log=(RUN/f'node-{i}.stderr').open('a')
 nodes[i]=subprocess.Popen([str(ROOT/'worker'),str(NODE_PATHS.get(i,RUN/f'node-{i}')),str(RUN/'genesis.json'),str(i)],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=log,text=True,bufsize=1);log.close()
def call(i,op,allow=False,**kw):
 p=nodes[i];p.stdin.write(json.dumps(dict(op=op,ms=ms,**kw))+'\n');p.stdin.flush()
 with selectors.DefaultSelector() as selector:
  selector.register(p.stdout,selectors.EVENT_READ)
  if not selector.select(20):raise TimeoutError(f'node {i} {op}')
 line=p.stdout.readline()
 if not line:raise RuntimeError(f'worker {i} terminated: {p.poll()}')
 r=json.loads(line)
 if not r['ok'] and not allow:raise RuntimeError(f'node {i} {op}: {r}')
 return r if allow else r['result']
def rpc(i,method,params):
 r=call(i,'rpc',request={'jsonrpc':'2.0','id':1,'method':method,'params':params})
 if 'error' in r:raise RuntimeError(r)
 return r['result']
def observe(i,s):
 states[i]=s;h=int(s['height'],16);identity=(s['hash'],s['state_root'])
 if h in seen and seen[h]!=identity:check('no_conflicting_finalized_state',False,(i,h,seen[h],identity))
 seen[h]=identity
 events.append(dict(ms=ms,phase=phase,node=i,kind='head',height=h,hash=s['hash'],state_root=s['state_root'],detail=''))
def connected(i,j):return nodes[i] is not None and nodes[j] is not None and groups[i]==groups[j]
def heights():return [int(s['height'],16) for i,s in enumerate(states) if nodes[i] is not None]
def sync():
 # Deliver real certified block envelopes through the project's actual RPC parser.
 for j in range(N):
  if nodes[j] is None:continue
  sources=[i for i in range(N) if i!=j and connected(i,j)]
  if not sources:continue
  i=max(sources,key=lambda i:int(states[i]['height'],16))
  h=int(states[j]['height'],16)
  if int(states[i]['height'],16)<=h:continue
  for block in rpc(i,'nano_networkBlocks',[hex(h)])['blocks']:
   result=rpc(j,'validator_submitBlock',[block]);check('certified_catchup_accepted',result.get('success'),result)
   events.append(dict(ms=ms,phase=phase,node=j,kind='certified_import',height=int(result['blockNumber'],16),hash=result['blockHash'],state_root='',detail=f'from {i}'))
  observe(j,call(j,'status'))
def step(noise=False):
 global ms,seq
 ms+=200
 while queue and queue[0][0]<=ms:
  _,_,i,j,message=heapq.heappop(queue)
  if not connected(i,j):continue
  r=call(j,'receive',allow=True,message=message)
  if r['ok']:observe(j,r['result'])
  else:
   # Delays across height/round boundaries are normal; any other failure is visible.
   error=r['error'];expected=error in ('reactor height mismatch','reactor round mismatch')
   events.append(dict(ms=ms,phase=phase,node=j,kind='rejected_message',height=int(states[j]['height'],16),hash='',state_root='',detail=error))
   check('only_stale_or_future_messages_rejected',expected,error)
 for i in range(N):
  if nodes[i] is not None:observe(i,call(i,'tick'))
 if ms%1000==0:sync()
 for i in range(N):
  if nodes[i] is None:continue
  message=states[i]['snapshot']
  if message is None:continue
  wire=json.dumps(message,sort_keys=True)
  if last_sent.get(i)==wire and ms%1000:continue
  last_sent[i]=wire
  for j in range(N):
   if i==j or not connected(i,j):continue
   if noise and RNG.random()<.12:continue
   for _ in range(2 if noise and RNG.random()<.25 else 1):
    seq+=1;heapq.heappush(queue,(ms+RNG.randint(1,8 if noise else 2)*200,seq,i,j,message))
def until(target,budget=180000,noise=False,ids=None):
 end=ms+budget;ids=ids or [i for i in range(N) if nodes[i] is not None]
 while ms<end:
  if all(int(states[i]['height'],16)>=target for i in ids):return
  step(noise)
 check('progress_within_virtual_budget',False,{'target':target,'heads':heights()})
def common():
 sync();hs=heights();check('all_live_nodes_converged',len(set(hs))==1,hs);return hs[0]
def main():
 global phase
 report={}
 try:
  boot=subprocess.run([str(ROOT/'worker'),'--bootstrap',str(ROOT/'source'),str(RUN)],check=True,text=True,capture_output=True)
  (RUN/'bootstrap.json').write_text(boot.stdout);check('four_real_staking_receipts',len(json.loads(boot.stdout)['staking_receipts'])==4)
  for i in range(N):launch(i);observe(i,call(i,'status'))
  phase='normal';tx=call(0,'transfer')
  for i in range(1,4):check('signed_transaction_gossip',call(i,'submit',raw=tx['raw'])['accepted'])
  until(3);h=common()
  for i in range(N):
   receipt=call(i,'receipt',hash=tx['hash']);check('real_transfer_committed',receipt['found'] and receipt['success'])
   account=receipt['state'].get('0x00000000000000000000000000000000000000aa',{})
   check('recipient_credited_seven',int(account.get('balance','0'),0)==7,account)
  phase='partition_2_2';groups[:]=[0,0,1,1];queue.clear();before=heights();end=ms+900000
  while ms<end:step()
  # No pre-partition packets survive the cut; a stored local quorum may finish once.
  after=heights();check('no_sustained_progress_without_quorum',max(after)<=max(before)+1,{'before':before,'after':after})
  phase='heal_2_2';groups[:]=[0]*4;last_sent.clear();until(max(after)+3);common()
  phase='partition_3_1';groups[:]=[0,0,0,1];queue.clear();before=heights();target=max(before)+3;until(target,ids=[0,1,2]);check('isolated_node_stays_behind',int(states[3]['height'],16)<target,heights())
  phase='heal_3_1';groups[:]=[0]*4;last_sent.clear();sync();until(target+2);common()
  phase='crash';nodes[3].kill();nodes[3].wait();nodes[3].stdin.close();nodes[3].stdout.close();nodes[3]=None;queue.clear();target=max(heights())+3;until(target);check('three_nodes_continue_after_sigkill',min(heights())>=target)
  phase='restart';launch(3);observe(3,call(3,'status'));check('durable_reopen_verified',call(3,'audit').get('verified') is True);last_sent.clear();sync();until(target+2);common()
  phase='loss_delay_duplicates';target=max(heights())+5;until(target,noise=True);common()
  phase='certificate_tampering';block=rpc(0,'nano_networkBlocks',['0x0'])['blocks'][0]
  for label,mutate in [('missing',lambda b:b.pop('bftCertificate')),('insufficient',lambda b:b['bftCertificate'].__setitem__('votes',b['bftCertificate']['votes'][:1])),('duplicate',lambda b:b['bftCertificate'].__setitem__('votes',[b['bftCertificate']['votes'][0]]*3))]:
   bad=copy.deepcopy(block);mutate(bad);result=rpc(3,'validator_submitBlock',[bad]);check('reject_'+label+'_certificate',result.get('success') is False,result)
  phase='final_audit'
  histories=[]
  for i in range(N):
   blocks=[];cursor=0
   while True:
    batch=rpc(i,'nano_networkBlocks',[hex(cursor)])['blocks']
    if not batch:break
    blocks.extend(batch);cursor+=len(batch)
   histories.append(blocks)
  (RUN/'history-envelopes.json').write_text(json.dumps(histories,indent=2))
  # A quorum certificate need not have identical signers/order on each node.
  # Blockchain::audit below independently verifies every persisted certificate.
  bodies=[[{k:v for k,v in b.items() if k!='bftCertificate'} for b in history] for history in histories]
  check('entire_block_history_identical',all(b==bodies[0] for b in bodies[1:]),[len(b) for b in histories])
  for i in range(N):check('native_replay_audit',call(i,'audit').get('verified') is True)
  check('no_finalized_conflict',True,f'{len(seen)} observed heights')
  report['success']=True
 except Exception as e:
  report.update(success=False,error=str(e));print('FAIL',repr(e),flush=True)
 finally:
  for i,p in enumerate(nodes):
   if p is not None:
    if p.poll() is None:p.terminate()
    p.wait(timeout=10);p.stdin.close();p.stdout.close()
  pd.DataFrame(events).to_parquet(RUN/'events.parquet',index=False)
  pd.DataFrame(checks).to_parquet(RUN/'checks.parquet',index=False)
  usage=resource.getrusage(resource.RUSAGE_CHILDREN)
  report.update(native_cpp_executed=True,python_consensus_reimplementation=False,transport='virtual JSON pipes; real C++ BFT/Shanghai execution and RocksDB',nodes=N,virtual_seconds=ms/1000,wall_seconds=time.monotonic()-start,child_cpu_seconds=usage.ru_utime+usage.ru_stime-cpu0.ru_utime-cpu0.ru_stime,child_peak_rss_bytes=usage.ru_maxrss,observed_heights=len(seen),final_heights=[int(s['height'],16) if s else None for s in states],checks=len(checks),failed_checks=sum(not c['passed'] for c in checks),scenario_phases=list(dict.fromkeys(e['phase'] for e in events)),seed=SEED,worker_sha256=hashlib.sha256((ROOT/'worker').read_bytes()).hexdigest(),driver_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),source_provenance=json.loads((ROOT/'build-provenance.json').read_text()),limits=['Synthetic four-validator genesis with real executed staking deposits; shipped genesis unchanged','Virtual transport does not test libp2p/WAN or physical power use','Beacon lifecycle, bridge, migration, disk exhaustion, remote CI and independent security review are not qualified'])
  (RUN/'report.json').write_text(json.dumps(report,indent=2)+'\n');(ROOT/'latest-run.txt').write_text(str(RUN)+'\n');print(json.dumps({k:v for k,v in report.items() if k!='source_provenance'},indent=2),flush=True)
 raise SystemExit(0 if report['success'] else 1)

if __name__=="__main__":main()
