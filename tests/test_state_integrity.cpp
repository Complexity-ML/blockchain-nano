#include "nano/rpc.hpp"
#include "nano/block_auth.hpp"
#include "nano/receipt.hpp"
#include "../src/consensus_execution_snapshot_json.hpp"
#include <filesystem>
#include <iostream>
#include <unistd.h>
using namespace nano;
namespace {
size_t checks=0;
void check(bool valid,const char* message){++checks;if(!valid)throw std::runtime_error(message);}
template<class F> void rejects(F action,const char* message){bool hit=false;try{action();}catch(const std::invalid_argument&){hit=true;}check(hit,message);}
}
int main(){try{
 const auto key=bytes(Int(1),32);const auto sender=public_address(public_key(key));
 const auto lower=address(sender),mixed=checksum_address(sender);
 for(const auto& aliases:std::vector<std::pair<std::string,std::string>>{{lower,mixed},{lower,lower.substr(2)}}){
  check(aliases.first!=aliases.second,"distinct alias fixture");
  rejects([&]{State::from_json({{aliases.first,{{"balance","0x64"},{"storage",{{"0x1","0x11"}}}}},{aliases.second,{{"balance","0xc8"},{"storage",{{"0x2","0x22"}}}}}});},"normalized duplicate account addresses rejected");
 }
 for(const auto& bad:std::vector<Json>{Json::array(),Json("state"),Json{{sender,Json::array()}},Json{{sender,{{"storage",Json::array()}}}}})rejects([&]{State::from_json(bad);},"state and account shapes validated");
 const std::string destination=create_address(sender,0);
 const auto clean=State::from_json({{sender,{{"balance","0x1000000000000000000000"}}}});
 for(const auto& account:std::vector<Json>{Json{{"storage",{{"0x0","0x9"}}}},Json{{"nonce","0x0"},{"balance","0x0"},{"code","0x"},{"storage",{{"0x0","0x9"},{"0x1","0xa"}}}}}){
  auto alloc=clean.to_json();alloc[destination]=account;const auto state=State::from_json(alloc);
  check(state.root()==clean.root(),"empty-account normalization preserves committed state root");
  check(state.get(destination).empty()&&state.get(destination).storage.empty(),"uncommitted empty-account storage discarded");
  check(State::from_json(state.to_json()).to_json()==state.to_json(),"normalized state serialization is stable");
 }
 for(const auto& account:std::vector<Json>{Json{{"balance","0x1"}},Json{{"nonce","0x1"}},Json{{"code","0x00"}}}){
  auto funded=account;funded["storage"]={{"0x0","0x9"}};const auto state=State::from_json({{destination,funded}});
  check(state.get_storage(destination,0)==9,"committed account storage retained");
  check(state.root()!=State{}.root(),"committed storage-bearing account changes state root");
 }
 const auto root=std::filesystem::temp_directory_path()/("nano-state-integrity-"+std::to_string(getpid()));
 struct Cleanup{std::filesystem::path p;~Cleanup(){std::error_code e;std::filesystem::remove_all(p,e);}} cleanup{root};
 for(const auto& fork:std::vector<std::string>{"Paris","Shanghai"}){
  Json spec={{"config",{{"chainId",1337},{"consensus","pos"},{"posSignatureVersion",1},{"bootstrapValidator",sender},{"evmFork",fork}}},{"alloc",clean.to_json()}};
  const auto ordinary=Genesis::from_json(spec);spec["alloc"][destination]={{"storage",{{"0x0","0x9"}}}};const auto normalized=Genesis::from_json(spec);
  check(ordinary.block.header.hash()==normalized.block.header.hash(),"genesis identity preserved by empty-account normalization");
  const auto path=root/fork;Bytes accepted_hash;
  {
   Blockchain a(path/"ordinary",ordinary),b(path/"normalized",normalized);
   Transaction tx;tx.gas=100000;tx.gas_price=2000000000;tx.data=unhex("60006000f3");const auto signed_tx=SignedTransaction::sign(tx,key);
   check(a.submit(signed_tx)&&b.submit(signed_tx),"same CREATE transaction admitted by both nodes");
   auto first=a.block_template(sender,24),second=b.block_template(sender,24);
   check(first.header.hash()==second.header.hash(),"equal committed states produce equal execution commitments");
   sign_block(first,key,1337,ordinary.block.header.hash());a.import_block(first,24);b.import_block(first,24);accepted_hash=first.header.hash();
   check(a.state().root()==b.state().root(),"normalized node imports the same signed block");
   check(a.store().receipt(signed_tx.hash())->success&&b.store().receipt(signed_tx.hash())->success,"CREATE succeeds identically on both nodes");
  }
  {Blockchain reopened(path/"normalized",normalized);check(reopened.tip().header.hash()==accepted_hash&&reopened.state().get(destination).nonce==1,"normalized state remains consistent after database reopen");}
 }
 Receipt receipt;receipt.sender=sender;
 for(const char* type:{"0x5","0xffffffff","0x100000000","0x100000002","0x100000004","0xffffffffffffffff","0x10000000000000000","-1"}){
  auto json=receipt.to_json();json["type"]=type;rejects([&]{Receipt::from_json(json);},"receipt type validated before narrowing");
 }
 for(unsigned type=0;type<=4;++type){receipt.type=type;check(Receipt::from_json(receipt.to_json()).encode()==receipt.encode(),"valid receipt type round trip preserved");}
 for(unsigned type=0;type<=4;++type){
  Block block;block.header.withdrawals_root=withdrawals_root(Json::array());Transaction tx;tx.type=type;tx.to=sender;block.transactions.push_back(SignedTransaction::sign(tx,key));
  const auto rpc=block.to_json(true),snapshot=snapshot_detail::execution_block_json(block);
  check(quantity(rpc.at("size"))==Int(execution_rlp_size(block)),"current block JSON retains actual RLP size");
  check(rpc.contains("withdrawals")&&rpc.at("withdrawals").empty(),"current block JSON retains empty withdrawals");
  check(quantity(snapshot.at("size"))==Int(500+block.transactions[0].raw().size()),"checkpoint JSON retains historical size field");
  check(!snapshot.contains("withdrawals"),"checkpoint JSON retains historical empty-list omission");
  check(type<2||!snapshot.at("transactions")[0].contains("gasPrice"),"checkpoint transaction JSON excludes derived RPC price");
  auto imported=Block::from_json(snapshot);check(imported.transactions[0].raw()==block.transactions[0].raw()&&imported.header.hash()==block.header.hash(),"legacy checkpoint presentation preserves authenticated execution data");
 }
 std::cout<<checks<<" state integrity and checkpoint compatibility checks passed\n";return 0;
}catch(const std::exception& e){std::cerr<<"After "<<checks<<" checks: "<<e.what()<<'\n';return 1;}}
