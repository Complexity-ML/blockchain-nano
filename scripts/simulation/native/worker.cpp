#include "nano/bft_reactor.hpp"
#include "nano/rpc.hpp"
#include <fstream>
#include <iostream>
using namespace nano;
Json read(const std::filesystem::path& p){Json j;std::ifstream(p)>>j;return j;}
int main(int argc,char** argv){try{
 if(argc==4&&std::string(argv[1])=="--bootstrap"){
  auto source=std::filesystem::path(argv[2]),root=std::filesystem::path(argv[3]);
  auto spec=read(source/"genesis/testnet.json");auto staking=read(source/"contracts/NanoStaking.json");
  std::vector<Bytes> keys;std::vector<std::string> addrs;Json alloc=Json::object();Int minimum=ProofOfStake::minimum_stake;
  for(unsigned i=1;i<=4;++i){keys.push_back(bytes(Int(i),32));addrs.push_back(public_address(public_key(keys.back())));alloc[addrs.back()]={{"balance",quantity(Int(minimum*10))}};}
  auto& config=spec["config"];config["bootstrapValidator"]=addrs[0];auto registry=create_address(addrs[0],0);config["stakingContract"]=registry;spec["alloc"]=alloc;
  auto seed=Genesis::from_json(spec);State registered;Json receipts=Json::array();
  {Blockchain setup(root/"setup",seed);
   for(unsigned i=0;i<4;++i){Transaction tx;tx.chain_id=seed.chain_id;tx.value=minimum;tx.gas=3000000;tx.gas_price=2000000000;
    if(i==0)tx.data=unhex(staking.at("bytecode"));else{tx.to=registry;tx.data=unhex(staking.at("methodIdentifiers").at("registerValidator()"));}
    auto signed_tx=SignedTransaction::sign(tx,keys[i]);if(!setup.submit(signed_tx))throw std::runtime_error("bootstrap admission failed");
    auto selected=setup.next_validator();size_t k=0;while(k<4&&address(addrs[k])!=address(*selected))++k;if(k==4)throw std::runtime_error("unknown proposer");
    setup.validate_signed(keys[k],Int((i+1)*12));auto receipt=setup.store().receipt(signed_tx.hash());if(!receipt||!receipt->success)throw std::runtime_error("staking execution failed");
    receipts.push_back({{"tx",hex(signed_tx.hash())},{"success",receipt->success}});
   }registered=setup.state();
  }
  config["bftVersion"]=1;spec["alloc"]=registered.to_json();std::ofstream(root/"genesis.json")<<spec.dump(2);
  std::cout<<Json({{"staking_receipts",receipts},{"synthetic_genesis",true},{"evmFork",config["evmFork"]}}).dump()<<std::endl;return 0;
 }
 if(argc!=4)throw std::runtime_error("worker ROOT GENESIS INDEX");
 auto root=std::filesystem::path(argv[1]);auto genesis=Genesis::from_json(read(argv[2]));auto key=bytes(Int(std::stoul(argv[3])+1),32);
 Blockchain chain(root/"chain",genesis);BftReactor reactor(chain,root/"journal",key);Rpc rpc(chain);
 auto status=[&](){auto h=chain.tip().header;return Json{{"height",quantity(h.number)},{"hash",hex(h.hash())},{"state_root",hex(h.state_root)},{"pending",chain.pending_count()},{"snapshot",reactor.snapshot()}};};
 std::string line;while(std::getline(std::cin,line)){try{auto q=Json::parse(line);auto op=q.at("op").get<std::string>();Json result;
 auto ms=q.value("ms",uint64_t(0));auto now=ConsensusRound::Clock::time_point{}+std::chrono::milliseconds(ms);Int wall(std::to_string(12+ms/1000));
 if(op=="tick"){reactor.tick(now,wall);result=status();}
 else if(op=="receive"){reactor.receive(q.at("message"),now,wall);result=status();}
 else if(op=="status")result=status();
 else if(op=="audit")result=chain.audit();
 else if(op=="rpc")result=rpc.handle(q.at("request"));
 else if(op=="transfer"){
  auto txkey=bytes(Int(1),32);Transaction tx;tx.chain_id=genesis.chain_id;tx.nonce=chain.pending_nonce(public_address(public_key(txkey)));tx.to="0x00000000000000000000000000000000000000aa";tx.value=7;tx.gas=21000;tx.gas_price=2000000000;
  auto signed_tx=SignedTransaction::sign(tx,txkey);if(!chain.submit(signed_tx))throw std::runtime_error("transfer admission failed");result={{"raw",hex(signed_tx.raw())},{"hash",hex(signed_tx.hash())}};
 }else if(op=="submit"){auto tx=SignedTransaction::decode(unhex(q.at("raw")));result={{"accepted",chain.submit(tx)}};}
 else if(op=="receipt"){auto receipt=chain.store().receipt(unhex(q.at("hash")));result={{"found",bool(receipt)},{"success",receipt&&receipt->success},{"state",chain.state().to_json()}};}
 else if(op=="quit")break;else throw std::runtime_error("unknown command");
 std::cout<<Json({{"ok",true},{"result",result}}).dump()<<std::endl;
 }catch(const std::exception& e){std::cout<<Json({{"ok",false},{"error",e.what()}}).dump()<<std::endl;}}
 return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<std::endl;return 1;}}
