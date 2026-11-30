#include "nano/rpc.hpp"
#include <fstream>
#include <iostream>
#include <unistd.h>
using namespace nano;
namespace {
unsigned checks=0;
void check(bool value,const char* why){++checks;if(!value)throw std::runtime_error(why);}
Bytes abi_word(const Int& value){return bytes(value,32);}
Bytes tuple(const FinalityVote& v){
 Bytes out;auto add=[&](const Bytes& part){out.insert(out.end(),part.begin(),part.end());};
 add(abi_word(Int(std::to_string(v.height))));add(abi_word(Int(std::to_string(v.round))));add(abi_word(Int(unsigned(v.step))));add(v.validator_set_hash);add(v.block_hash.value_or(Bytes(32)));add(abi_word(Int(v.block_hash?0:1)));add(abi_word(integer(unhex(v.validator))));add(abi_word(Int(256)));add(abi_word(Int(v.signature.size())));add(v.signature);while(out.size()%32)out.push_back(0);return out;
}
}
int main(){try{
 Json artifact;std::ifstream("contracts/NanoStaking.json")>>artifact;
 auto root=std::filesystem::temp_directory_path()/("nano-bft-staking-"+std::to_string(getpid()));
 struct Cleanup{std::filesystem::path path;~Cleanup(){std::filesystem::remove_all(path);}} cleanup{root};
 auto key1=bytes(Int(1),32),key2=bytes(Int(2),32);auto first=public_address(public_key(key1)),second=public_address(public_key(key2)),registry=create_address(first,0);Int minimum=ProofOfStake::minimum_stake;
 auto genesis=Genesis::from_json({{"config",{{"chainId",77777},{"consensus","pos"},{"posSignatureVersion",1},{"bootstrapValidator",first},{"stakingContract",registry},{"evmFork","Shanghai"}}},{"alloc",{{first,{{"balance",quantity(Int(minimum*10))}}},{second,{{"balance",quantity(Int(minimum*10))}}}}}});
 Bytes final_root;
 {Blockchain chain(root,genesis);Rpc rpc(chain);
 auto selector=[&](const std::string& prefix){for(const auto& item:artifact.at("methodIdentifiers").items())if(item.key().starts_with(prefix+"("))return unhex(item.value());throw std::runtime_error("missing ABI method");};
 auto produce=[&](){auto selected=chain.next_validator();check(bool(selected),"known proposer exists");return chain.validate_signed(address(*selected)==address(first)?key1:key2,Int(chain.tip().header.timestamp+12));};
 auto send=[&](const Bytes& key,const Bytes& data,Int value=0,bool deploy=false){Transaction tx;tx.chain_id=77777;tx.nonce=chain.pending_nonce(public_address(public_key(key)));tx.gas=5000000;tx.gas_price=2000000000;tx.value=value;tx.data=data;if(!deploy)tx.to=registry;auto signed_tx=SignedTransaction::sign(tx,key);check(chain.submit(signed_tx),"real transaction admitted");produce();auto receipt=chain.store().receipt(signed_tx.hash());check(bool(receipt),"real receipt committed");return *receipt;};
 auto view=[&](const Bytes& data){auto reply=rpc.handle({{"jsonrpc","2.0"},{"id",1},{"method","eth_call"},{"params",Json::array({{{"to",registry},{"data",hex(data)}},"latest"})}});check(reply.contains("result"),"contract view succeeds");return unhex(reply.at("result"));};
 check(send(key1,unhex(artifact.at("bytecode")),Int(minimum*2),true).success,"registry deployed by actual EVM");
 check(view(selector("genesisHash"))==genesis.block.header.hash(),"contract domain is actual genesis");
 check(integer(view(selector("chainId")))==77777,"contract domain chain id");
 check(!send(key1,selector("requestExit")).success,"last active validator cannot request exit");
 check(send(key2,selector("registerValidator"),minimum).success,"second validator activated");
 auto height=u64(chain.tip().header.number);
 FinalityVote a;a.height=height;a.round=0;a.step=VoteStep::prevote;a.validator=second;a.validator_set_hash=voting_set_hash(chain.voting_set());a.block_hash=keccak(Bytes{1});sign_vote(a,key2,77777,genesis.block.header.hash());
 auto b=a;b.block_hash=keccak(Bytes{2});sign_vote(b,key2,77777,genesis.block.header.hash());
 auto hash_call=[&](const FinalityVote& v){return view(concat(selector("voteSigningHash"),concat(abi_word(Int(32)),tuple(v))));};
 check(hash_call(a)==vote_signing_hash(a,77777,genesis.block.header.hash()),"Solidity signing hash matches native C++");
 auto nil=a;nil.block_hash.reset();nil.height=UINT64_MAX;nil.round=UINT64_MAX;nil.step=VoteStep::precommit;sign_vote(nil,key2,77777,genesis.block.header.hash());
 check(hash_call(nil)==vote_signing_hash(nil,77777,genesis.block.header.hash()),"nil and uint64 boundaries match native C++");
 auto report=[&](const FinalityVote& x,const FinalityVote& y){auto left=tuple(x),right=tuple(y);return concat(selector("reportDoubleVote"),concat(abi_word(Int(64)),concat(abi_word(Int(64+left.size())),concat(left,right))));};
 auto reject=[&](FinalityVote x,FinalityVote y){auto before=chain.stake(second);check(!send(key1,report(x,y)).success,"invalid slashing proof reverted");check(chain.stake(second)==before,"invalid proof preserves deposited principal");};
 reject(a,a);
 auto bad=b;bad.signature[0]^=1;reject(a,bad);
 bad=b;bad.round=1;sign_vote(bad,key2,77777,genesis.block.header.hash());reject(a,bad);
 bad=b;bad.step=VoteStep::precommit;sign_vote(bad,key2,77777,genesis.block.header.hash());reject(a,bad);
 auto foreign_a=a,foreign_b=b;sign_vote(foreign_a,key2,1,genesis.block.header.hash());sign_vote(foreign_b,key2,1,genesis.block.header.hash());reject(foreign_a,foreign_b);
 auto other=keccak(Bytes{3});sign_vote(foreign_a,key2,77777,other);sign_vote(foreign_b,key2,77777,other);reject(foreign_a,foreign_b);
 bad=b;Int order("0xfffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364141");auto high=bytes(Int(order-integer(Bytes(bad.signature.begin()+32,bad.signature.begin()+64))),32);std::copy(high.begin(),high.end(),bad.signature.begin()+32);bad.signature[64]^=1;reject(a,bad);
 auto escrow=chain.state().get(registry).balance;check(send(key1,report(a,b)).success,"valid double vote applies penalty");
 Int remainder=minimum-minimum/10;check(chain.stake(second)==remainder,"ten percent penalty applied in canonical state");check(chain.voting_set().size()==1,"underfunded signer removed from voting set");check(chain.state().get(registry).balance==escrow,"reporter cannot collect principal or penalty");check(integer(view(selector("forfeitedStake")))==minimum/10,"forfeited funds accounted for");
 reject(a,b);reject(b,a);check(chain.stake(second)==remainder,"order-independent replay protection");
 check(!send(key2,selector("withdrawStake")).success,"withdraw requires explicit exit");
 check(send(key2,selector("requestExit")).success,"penalized inactive validator can request exit");
 auto exit_at=chain.tip().header.number;check(!send(key2,selector("withdrawStake")).success,"challenge window enforced");
 while(chain.tip().header.number<exit_at+100)produce();
 auto before=chain.state().get(second).balance;auto withdrawn=send(key2,selector("withdrawStake"));check(withdrawn.success,"withdrawal at completed evidence window");
 check(chain.state().get(second).balance==before+remainder-withdrawn.gas_used*2000000000,"exact remaining principal refunded minus native gas cost");check(chain.stake(second)==0,"withdrawn principal removed from registry");
 check(send(key2,selector("registerValidator"),minimum).success,"new registration after withdrawal");reject(a,b);check(chain.stake(second)==minimum,"old evidence cannot target new registration");
 check(send(key2,selector("requestExit")).success&&chain.voting_set().size()==1,"active exit removes current voting rights");
 check(chain.audit().at("verified")==true,"complete native history audit");final_root=chain.state().root();
 }
 {Blockchain reopened(root,genesis);check(reopened.state().root()==final_root&&reopened.audit().at("verified")==true,"slashing and withdrawal survive durable reopen");}
 std::cout<<Json{{"scenario","bft-staking-lifecycle"},{"checks",checks},{"passed",true},{"productionQualified",false}}.dump()<<std::endl;return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<std::endl;return 1;}}
