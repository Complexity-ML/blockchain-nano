"""Exercise staking/penalties and stopped backup recovery through the real native worker."""
import os
os.environ['NANO_SIM_NODES']='5';os.environ['NANO_SIM_TAG']='lifecycle-'
import simulate as n
from pathlib import Path
import subprocess,json,copy,hashlib,shutil,time,resource
ROOT=n.ROOT;RUN=n.RUN;check=n.check
artifact=ROOT/'source/contracts/NanoStaking.json';contract=json.loads(artifact.read_text())
registry='';minimum=0;addresses=[]
def abi(method,args=()):
 def exact(value):
  if type(value) is int:return str(value)
  if isinstance(value,(list,tuple)):return [exact(v) for v in value]
  return value
 return subprocess.check_output(['node',str(Path(__file__).with_name('abi.mjs'))],input=json.dumps({'artifact':str(artifact),'method':method,'args':exact(args)}),text=True).strip()
def view(method,args=(),node=0):
 return n.rpc(node,'eth_call',[{'to':registry,'data':abi(method,args)},'latest'])
def scalar(method,args=(),node=0):return int(view(method,args,node),16)
def balance(who,node=0):return int(n.rpc(node,'eth_getBalance',[who,'latest']),16)
def send(key,data,value=0,to=None,expected=True,label='transaction'):
 tx=n.call(0,'transaction',key=key,data=data,value=hex(value),to=to)
 for i in range(1,5):
  if n.nodes[i] is not None:check(label+'_gossip',n.call(i,'submit',raw=tx['raw'])['accepted'])
 end=n.ms+180000
 while n.ms<end:
  receipt=n.rpc(0,'eth_getTransactionReceipt',[tx['hash']])
  if receipt is not None:
   check(label+'_receipt',receipt['status']==('0x1' if expected else '0x0'),receipt)
   n.sync();return tx,receipt
  n.step()
 check(label+'_inclusion',False,tx['hash'])
def invoke(key,method,args=(),value=0,expected=True,label=None):return send(key,abi(method,args),value,registry,expected,label or method)
def stop(i,kill=False):
 p=n.nodes[i]
 if kill:p.kill()
 else:p.stdin.write(json.dumps({'op':'quit'})+'\n');p.stdin.flush()
 p.wait(timeout=10);p.stdin.close();p.stdout.close();n.nodes[i]=None;n.queue.clear()
 if not kill:check('native_clean_stop',p.returncode==0)
def file_pins(root):
 pins={}
 for p in sorted(root.rglob('*')):
  if p.is_symlink():raise ValueError('symlink in fixture backup')
  if p.is_file():pins[str(p.relative_to(root))]=hashlib.sha256(p.read_bytes()).hexdigest()
 return pins
def verify_copy(root,pins):return file_pins(root)==pins
def members(node=0):return {v['address'].lower():int(v['power'],16) for v in n.call(node,'status')['members']}
def histories():
 all_blocks=[]
 for i in range(5):
  blocks=[];cursor=0
  while True:
   page=n.rpc(i,'nano_networkBlocks',[hex(cursor)])['blocks']
   if not page:break
   blocks+=page;cursor+=len(page)
  all_blocks.append(blocks)
 (RUN/'history-envelopes.json').write_text(json.dumps(all_blocks,indent=2))
 bodies=[[{k:v for k,v in b.items() if k!='bftCertificate'} for b in blocks] for blocks in all_blocks]
 check('entire_native_history_identical',all(b==bodies[0] for b in bodies[1:]),[len(b) for b in bodies])
report={}
try:
 n.phase='genesis'
 boot=subprocess.run([str(ROOT/'worker'),'--bootstrap-lifecycle',str(ROOT/'source'),str(RUN)],check=True,text=True,capture_output=True)
 (RUN/'bootstrap.json').write_text(boot.stdout);fixture=json.loads(boot.stdout);registry=fixture['registry'];minimum=int(fixture['minimum_stake'],16);addresses=fixture['addresses']
 for i in range(5):n.launch(i);n.observe(i,n.call(i,'status'))
 check('one_bootstrap_voter',len(members())==1)
 n.phase='real_contract_deployment'
 _,deploy=send(0,contract['bytecode'],minimum,label='deployment')
 check('contract_address',deploy['contractAddress'].lower()==registry.lower())
 check('domain_bound_to_actual_genesis',view('genesisHash')==n.states[0]['genesis_hash'])
 check('domain_bound_to_chain_id',scalar('chainId')==77777)
 n.phase='register_four'
 for i in range(1,4):invoke(i,'registerValidator',value=minimum)
 check('four_actual_voters',len(members())==4)
 n.call(4,'tick');check('fifth_is_observer_before_deposit',n.call(4,'status')['snapshot'] is None)
 n.phase='deposit_activation'
 invoke(4,'registerValidator',value=minimum-1,expected=False,label='insufficient_deposit')
 check('insufficient_deposit_no_membership',len(members())==4 and scalar('getStake',[addresses[4]])==0)
 _,joined=invoke(4,'registerValidator',value=minimum)
 join_height=int(joined['blockNumber'],16);cert=n.call(0,'certificate',height=hex(join_height))
 check('parent_quorum_authorizes_membership',len(cert['validators'])==4 and len(cert['next_validators'])==5)
 for i in range(5):check('all_nodes_derive_five_voters',len(members(i))==5)
 escrow=balance(registry);invoke(4,'registerValidator',value=minimum,expected=False,label='duplicate_deposit');check('duplicate_deposit_rolls_back',balance(registry)==escrow)
 invoke(4,'addStake',value=1);stake=minimum+1;check('stake_added_by_real_execution',scalar('getStake',[addresses[4]])==stake)
 invoke(4,'withdrawStake',expected=False,label='withdraw_without_exit')
 n.phase='validator_crash_recovery'
 stop(4,kill=True);target=max(n.heights())+3;n.until(target)
 n.launch(4);n.observe(4,n.call(4,'status'));check('crashed_validator_native_audit',n.call(4,'audit').get('verified') is True);n.sync();n.until(target+1);n.common()
 n.phase='verified_double_vote'
 proof=n.call(0,'proof',key=4,nil_first=os.environ.get('NANO_SIM_NIL_PROOF')=='1');height=proof['votes'][0][0]
 for index,vote in enumerate(proof['votes']):check('cpp_and_contract_signing_hash_match',view('voteSigningHash',[vote])==proof['hashes'][index])
 for edge_height,edge_round,precommit in [('0x80','0x100',False),('0xffffffffffffffff','0xffffffffffffffff',True)]:
  edge=n.call(0,'proof',key=4,height=edge_height,round=edge_round,precommit=precommit,nil_first=True)
  for index,vote in enumerate(edge['votes']):check('cpp_and_contract_hash_boundaries_match',view('voteSigningHash',[vote])==edge['hashes'][index])
 n.until(max(n.heights())+1)
 invalid=[]
 invalid.append(('identical',[proof['votes'][0],proof['votes'][0]]))
 forged=copy.deepcopy(proof['votes']);sig=bytearray.fromhex(forged[1][7][2:]);sig[0]^=1;forged[1][7]='0x'+sig.hex();invalid.append(('forged',forged))
 other_round=copy.deepcopy(proof['votes']);other_round[1][1]+=1;invalid.append(('different_round',other_round))
 invalid.append(('foreign_chain',n.call(0,'proof',key=4,height=hex(height),chain_id='0x1')['votes']))
 invalid.append(('foreign_genesis',n.call(0,'proof',key=4,height=hex(height),genesis_hash='0x'+'11'*32)['votes']))
 invalid.append(('before_registration',n.call(0,'proof',key=4,height='0x1')['votes']))
 for label,pair in invalid:
  invoke(0,'reportDoubleVote',pair,expected=False,label='reject_'+label)
  check('invalid_proof_never_changes_stake',scalar('getStake',[addresses[4]])==stake,label)
 escrow=balance(registry);_,penalty_receipt=invoke(0,'reportDoubleVote',proof['votes']);penalty=stake//10
 check('ten_percent_actual_penalty',scalar('getStake',[addresses[4]])==stake-penalty)
 check('penalty_not_paid_to_reporter',balance(registry)==escrow and scalar('forfeitedStake')==penalty)
 check('penalty_removes_underfunded_voter',len(members())==4 and scalar('isValidator',[addresses[4]])==0)
 cert=n.call(0,'certificate',height=penalty_receipt['blockNumber']);check('penalty_committed_with_parent_quorum',len(cert['validators'])==5 and len(cert['next_validators'])==4)
 for pair in [proof['votes'],list(reversed(proof['votes']))]:invoke(0,'reportDoubleVote',pair,expected=False,label='reject_replayed_penalty')
 check('replayed_penalty_does_not_stack',scalar('getStake',[addresses[4]])==stake-penalty)
 late_proof=n.call(0,'proof',key=4,height=hex(height-1))
 expired_proof=n.call(0,'proof',key=4,height=hex(height-2))
 n.phase='exit_and_withdrawal'
 invoke(4,'requestExit')
 invoke(0,'reportDoubleVote',late_proof['votes'],label='evidence_remains_valid_during_exit');second_penalty=(stake-penalty)//10;penalty+=second_penalty
 check('exit_cannot_hide_recent_equivocation',scalar('getStake',[addresses[4]])==stake-penalty)
 unlock=scalar('withdrawAfter',[addresses[4]])
 invoke(4,'withdrawStake',expected=False,label='withdraw_before_challenge_delay')
 check('exiting_deposit_stays_locked',scalar('getStake',[addresses[4]])==stake-penalty)
 n.until(unlock-1,budget=300000);n.common()
 invoke(0,'reportDoubleVote',expired_proof['votes'],expected=False,label='expired_evidence')
 before=balance(addresses[4]);escrow=balance(registry)
 _,withdrawn=invoke(4,'withdrawStake');remaining=stake-penalty;gas=int(withdrawn['gasUsed'],16)*2000000000
 check('withdrawal_after_real_block_delay',int(withdrawn['blockNumber'],16)>=unlock)
 check('exact_principal_refunded_minus_gas',balance(addresses[4])==before+remaining-gas)
 check('escrow_keeps_only_forfeited_stake_and_other_deposits',balance(registry)==escrow-remaining)
 check('withdrawal_removes_deposit',scalar('getStake',[addresses[4]])==0 and len(members())==4)
 n.phase='re_registration'
 invoke(4,'registerValidator',value=minimum);check('re_registered_voting_rights',len(members())==5)
 invoke(0,'reportDoubleVote',proof['votes'],expected=False,label='old_evidence_cannot_penalize_new_registration')
 check('new_deposit_intact',scalar('getStake',[addresses[4]])==minimum)
 _,active_exit=invoke(3,'requestExit');cert=n.call(0,'certificate',height=active_exit['blockNumber'])
 check('active_exit_removes_vote_before_refund',len(cert['validators'])==5 and len(cert['next_validators'])==4 and scalar('getStake',[addresses[3]])==minimum)
 n.call(3,'tick');check('exited_validator_stops_signing',n.call(3,'status')['snapshot'] is None)
 n.phase='stopped_backup'
 n.common();backed=n.call(4,'status');stop(4);source=RUN/'node-4';package=RUN/'stopped-backup';pins=file_pins(source)
 check('backup_contains_chain_and_signing_journal',any(p.startswith('chain/') for p in pins) and any(p.startswith('journal/') for p in pins))
 shutil.copytree(source,package);check('backup_all_bytes_verified',verify_copy(package,pins) and verify_copy(source,pins))
 manifest={'format':'nano-native-stopped-copy-test-v1','height':backed['height'],'hash':backed['hash'],'state_root':backed['state_root'],'genesis_sha256':hashlib.sha256((RUN/'genesis.json').read_bytes()).hexdigest(),'files':pins,'signer_stayed_stopped_after_backup':True};(RUN/'backup-manifest.json').write_text(json.dumps(manifest,indent=2))
 corrupt=RUN/'corrupt-backup';shutil.copytree(package,corrupt);victim=next(p for p in sorted(corrupt.rglob('*')) if p.is_file());victim.write_bytes(victim.read_bytes()+b'corrupt');check('corrupt_backup_refused_before_native_open',not verify_copy(corrupt,pins))
 missing=RUN/'missing-journal-backup';shutil.copytree(package,missing);shutil.rmtree(missing/'journal');check('missing_signing_journal_refused',not verify_copy(missing,pins))
 wrong=RUN/'wrong-genesis-restore';shutil.copytree(package,wrong);spec=json.loads((RUN/'genesis.json').read_text());spec['config']['chainId']=77778;wrong_genesis=RUN/'wrong-genesis.json';wrong_genesis.write_text(json.dumps(spec))
 refused=subprocess.run([str(ROOT/'worker'),str(wrong),str(wrong_genesis),'4'],input='',text=True,capture_output=True,timeout=10);check('native_wrong_genesis_restore_refused',refused.returncode!=0,refused.stderr)
 n.phase='restore_and_catchup'
 target=max(n.heights())+3;n.until(target);restored=RUN/'restored-node-4';shutil.copytree(package,restored);check('restored_bytes_match_manifest',verify_copy(restored,pins))
 n.NODE_PATHS[4]=restored;n.launch(4);n.observe(4,n.call(4,'status'));current=n.states[4];check('native_restored_tip_matches_backup',all(current[k]==backed[k] for k in ['height','hash','state_root']))
 check('native_restored_replay_audit',n.call(4,'audit').get('verified') is True);n.sync();n.until(target+2);n.common();check('backup_and_original_remain_unchanged',verify_copy(package,pins) and verify_copy(source,pins))
 n.phase='final_audit';histories()
 for i in range(5):check('native_full_history_certificate_audit',n.call(i,'audit').get('verified') is True)
 check('all_final_memberships_identical',all(members(i)==members(0) for i in range(1,5)))
 report['success']=True
except Exception as error:
 n.checks.append(dict(phase=n.phase,name='unexpected_exception',passed=False,detail=str(error),ms=n.ms));report.update(success=False,error=str(error));print('FAIL',repr(error),flush=True)
finally:
 for i,p in enumerate(n.nodes):
  if p is not None:
   if p.poll() is None:p.terminate()
   p.wait(timeout=10);p.stdin.close();p.stdout.close()
 n.pd.DataFrame(n.events).to_parquet(RUN/'events.parquet',index=False);n.pd.DataFrame(n.checks).to_parquet(RUN/'checks.parquet',index=False)
 usage=resource.getrusage(resource.RUSAGE_CHILDREN)
 report.update(checks=len(n.checks),failed_checks=sum(not c['passed'] for c in n.checks),seed=n.SEED,nodes=5,native_cpp_executed=True,python_consensus_reimplementation=False,virtual_seconds=n.ms/1000,wall_seconds=time.monotonic()-n.start,child_cpu_seconds=usage.ru_utime+usage.ru_stime-n.cpu0.ru_utime-n.cpu0.ru_stime,final_heights=[int(s['height'],16) if s else None for s in n.states],source_provenance=json.loads((ROOT/'build-provenance.json').read_text()),contract_sha256=hashlib.sha256(artifact.read_bytes()).hexdigest(),worker_sha256=hashlib.sha256((ROOT/'worker').read_bytes()).hexdigest(),driver_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),nil_vote_proof=os.environ.get('NANO_SIM_NIL_PROOF')=='1',production_qualified=False,limits=['Synthetic test chain with public keys; no production deployment','Virtual transport does not qualify WAN/libp2p','Stopped physical copies only; signer never resumes from original after backup','Beacon lifecycle, live backup, migrations and independent security review are not qualified'])
 (RUN/'report.json').write_text(json.dumps(report,indent=2)+'\n');(ROOT/'latest-lifecycle-run.txt').write_text(str(RUN)+'\n');print(json.dumps({k:v for k,v in report.items() if k!='source_provenance'},indent=2),flush=True)
raise SystemExit(0 if report['success'] else 1)
