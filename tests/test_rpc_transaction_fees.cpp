#include "nano/rpc.hpp"
#include "nano/block_auth.hpp"
#include "nano/client.hpp"
#include "support/rocksdb.hpp"
#include <filesystem>
#include <iostream>
#include <memory>
#include <unistd.h>
using namespace nano;
namespace {
size_t checks=0;
void check(bool valid,const char* message){++checks;if(!valid)throw std::runtime_error(message);}
Json call(Rpc& rpc,const std::string& method,Json params=Json::array()){
 const auto response=rpc.handle({{"jsonrpc","2.0"},{"id",1},{"method",method},{"params",params}});
 if(response.contains("error"))throw std::runtime_error(method+": "+response.at("error").dump());
 return response.at("result");
}
void check_mined_prices(Rpc& rpc,const Block& block,const SignedTransaction& tx,const Int& expected){
 const auto by_hash=call(rpc,"eth_getTransactionByHash",{hex(tx.hash())});
 const auto by_number=call(rpc,"eth_getTransactionByBlockNumberAndIndex",{quantity(block.header.number),"0x0"});
 const auto by_block_hash=call(rpc,"eth_getTransactionByBlockHashAndIndex",{hex(block.header.hash()),"0x0"});
 const auto full_number=call(rpc,"eth_getBlockByNumber",{quantity(block.header.number),true});
 const auto full_hash=call(rpc,"eth_getBlockByHash",{hex(block.header.hash()),true});
 for(const auto& json:std::vector<Json>{by_hash,by_number,by_block_hash,full_number.at("transactions").at(0),full_hash.at("transactions").at(0)}){
  check(json.contains("gasPrice"),"mined RPC transaction exposes gasPrice");
  check(quantity(json.at("gasPrice"))==expected,"mined gasPrice is the effective included price");
  SignedTransaction restored{Transaction::from_json(json),quantity(json.at("v")),quantity(json.at("r")),quantity(json.at("s"))};
  check(restored.raw()==tx.raw(),"derived gasPrice does not change signed bytes");
 }
}
}
int main(){try{
 const auto producer_key=bytes(Int(1),32),sender_key=bytes(Int(2),32);
 const auto producer=public_address(public_key(producer_key)),sender=public_address(public_key(sender_key));
 const std::string recipient="0x00000000000000000000000000000000000000aa";
 const auto root=std::filesystem::temp_directory_path()/("nano-rpc-fees-"+std::to_string(getpid()));
 struct Cleanup{std::filesystem::path p;~Cleanup(){std::error_code e;std::filesystem::remove_all(p,e);}} cleanup{root};
 for(const auto& fork:std::vector<std::string>{"NanoExperimental","Paris","Shanghai"})for(unsigned type=0;type<=2;++type){
  for(unsigned fee_case=0;fee_case<(type==2?3u:1u);++fee_case){
   Json config={{"chainId",1337},{"consensus","pos"},{"posSignatureVersion",1},{"bootstrapValidator",producer}};
   if(fork!="NanoExperimental")config["evmFork"]=fork;
   const auto genesis=Genesis::from_json({{"config",config},{"alloc",{{sender,{{"balance","0x100000000000000000000000"}}}}}});
   const auto path=root/(fork+"-"+std::to_string(type)+"-"+std::to_string(fee_case));
   Transaction transaction;transaction.type=type;transaction.to=recipient;transaction.chain_id=1337;transaction.value=7;
   transaction.gas_price=2000000000;transaction.max_fee=fee_case==1?1000000000:2000000000;transaction.priority_fee=fee_case==2?0:1000000000;
   const auto tx=SignedTransaction::sign(transaction,sender_key);Block block;Int effective_price;
   {
    Blockchain chain(path,genesis);Rpc rpc(chain);
    check(call(rpc,"eth_sendRawTransaction",{hex(tx.raw())})==hex(tx.hash()),"signed fee transaction admitted");
    const auto pending=call(rpc,"eth_getTransactionByHash",{hex(tx.hash())});
    const Int pending_price=type==2?transaction.max_fee:transaction.gas_price;
    check(pending.contains("gasPrice")&&quantity(pending.at("gasPrice"))==pending_price,"pending gasPrice exposes fee cap");
    const auto pool=call(rpc,"txpool_content");
    check(quantity(pool.at("pending").at(address(sender)).at("0").at("gasPrice"))==pending_price,"pool gasPrice exposes fee cap");
    const Int sender_before=chain.state().get(sender).balance,producer_before=chain.state().get(producer).balance;
    block=chain.block_template(producer,24);sign_block(block,producer_key,1337,genesis.block.header.hash());
    const auto result=call(rpc,"validator_submitBlock",{block.to_json(true)});
    check(result.at("success")==true,"signed fee block accepted");
    const auto receipt=chain.store().receipt(tx.hash());check(bool(receipt)&&receipt->success,"fee receipt persisted");
    const Int base=*block.header.base_fee;
    effective_price=type==2?std::min(transaction.max_fee,Int(base+transaction.priority_fee)):transaction.gas_price;
    const Int charged=receipt->gas_used*effective_price;
    const Int burned=fork=="NanoExperimental"?Int(0):Int(receipt->gas_used*base);
    const Int earned=charged-burned;
    const Int producer_delta=chain.state().get(producer).balance-producer_before;
    check(sender_before-chain.state().get(sender).balance==charged+transaction.value,"sender pays gas and transferred value");
    check(producer_delta==ProofOfStake::block_reward+earned,"producer balance excludes burned base fees");
    check(quantity(result.at("gasFees"))==earned,"validator gasFees report actual producer income");
    check(quantity(result.at("totalReward"))==producer_delta,"validator totalReward matches balance increase");
    ValidatorStats stats(producer);stats.record(result);const auto recorded=stats.to_json("local",false);
    check(Int(recorded.at("total_gas_fees_wei").get<std::string>())==earned,"validator fee statistics exclude burn");
    check(Int(recorded.at("total_earned_wei").get<std::string>())==producer_delta,"validator total statistics match earned income");
    check_mined_prices(rpc,block,tx,effective_price);
    const auto rpc_receipt=call(rpc,"eth_getTransactionReceipt",{hex(tx.hash())});
    check(quantity(rpc_receipt.at("effectiveGasPrice"))==effective_price,"receipt and transaction effective price agree");
    const auto state=chain.state().root();
    check(call(rpc,"validator_submitBlock",{block.to_json(true)})==result&&chain.state().root()==state,"duplicate submission reports the same net income without paying twice");
   }
   if(type==2){
    // Emulate an existing pre-fix transaction index without gasPrice. Only the
    // temporary fixture is edited; the signed block and state remain intact.
    rocksdb::Options options;
    {
     std::unique_ptr<rocksdb::DB> db;
     check(test::open_rocksdb(options,path.string(),db).ok(),"legacy index fixture opens");
     std::string value;const auto key="tx/"+hex(tx.hash());
     check(db->Get(rocksdb::ReadOptions{},key,&value).ok(),"legacy transaction index found");
     auto json=Json::parse(value);json.erase("gasPrice");
     rocksdb::WriteOptions write;write.sync=true;
     check(db->Put(write,key,json.dump()).ok(),"legacy transaction index restored");
    }
   }
   {
    Blockchain reopened(path,genesis);Rpc rpc(reopened);
    check_mined_prices(rpc,block,tx,effective_price);
   }
  }
 }
 std::cout<<checks<<" RPC fee and validator income checks passed\n";return 0;
}catch(const std::exception& e){std::cerr<<"After "<<checks<<" checks: "<<e.what()<<'\n';return 1;}}
