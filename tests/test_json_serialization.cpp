#include "nano/core.hpp"
#include <iostream>
using namespace nano;
namespace {
size_t checks=0;
void check(bool valid,const char* message){++checks;if(!valid)throw std::runtime_error(message);}
template<class F> void rejects(F action,const char* message){
 bool rejected=false;try{action();}catch(const std::invalid_argument&){rejected=true;}
 check(rejected,message);
}
// Encode the actual block independently of the size-only implementation.
size_t encoded_size(const Block& block){
 std::vector<Rlp> transactions,uncles;
 for(const auto& tx:block.transactions){
  const auto raw=tx.raw();transactions.push_back(tx.tx.type?Rlp(raw):Rlp::decode(raw));
 }
 for(const auto& uncle:block.uncles)uncles.push_back(Rlp::decode(uncle.encode()));
 std::vector<Rlp> fields{Rlp::decode(block.header.encode()),Rlp(transactions),Rlp(uncles)};
 if(block.header.withdrawals_root){
  std::vector<Rlp> withdrawals;
  for(const auto& withdrawal:block.withdrawals)withdrawals.push_back(withdrawal_payload(withdrawal));
  fields.emplace_back(withdrawals);
 }
 return Rlp(fields).encode().size();
}
void check_size(const Block& block){
 const auto expected=Int(encoded_size(block));
 check(quantity(block.to_json(false).at("size"))==expected,"hash-only JSON reports encoded execution size");
 check(quantity(block.to_json(true).at("size"))==expected,"full JSON reports encoded execution size");
 check(quantity(block.to_transport_json().at("size"))==expected,"transport JSON reports encoded execution size");
}
}
int main(){try{
 const std::string recipient="0x0000000000000000000000000000000000000001";
 const auto key=bytes(Int(1),32);
 for(unsigned type=0;type<=4;++type){
  const auto tx=Transaction::from_json({{"type",quantity(Int(type))},{"to",recipient}});
  check(tx.type==type,"supported transaction type preserved");
  const auto signed_tx=SignedTransaction::sign(tx,key);
  check(SignedTransaction::decode(signed_tx.raw()).tx.type==type,"supported type survives signing and decoding");
 }
 for(const char* type:{"0x5","0xffffffff","0x100000000","0x100000002","0x100000004","0xffffffffffffffff","0x10000000000000000","-1"}){
  rejects([&]{(void)Transaction::from_json({{"type",type},{"to",recipient}});},"invalid transaction type rejected before narrowing");
 }
 check(Transaction::from_json({{"to",recipient}}).type==0,"omitted type retains legacy default");
 check(Transaction::from_json({{"to",recipient},{"maxFeePerGas","0x1"}}).type==2,"dynamic fee inference preserved");
 for(const auto& data:std::vector<Json>{
  {{"data","0xaaaa"},{"input","0xbbbb"}},
  {{"data","0x"},{"input","0x01"}},
  {{"data","0x01"},{"input","0x"}}
 })rejects([&]{(void)Transaction::from_json(data);},"conflicting calldata aliases rejected");
 for(const auto& data:std::vector<Json>{
  {{"data","0xaabb"}},{{"input","0xaabb"}},
  {{"data","0xaabb"},{"input","0xAABB"}}
 }){
  const auto tx=Transaction::from_json(data);
  check(tx.data==unhex("aabb"),"single or byte-equivalent calldata aliases accepted");
  const auto decoded=SignedTransaction::decode(SignedTransaction::sign(tx,key).raw());
  check(decoded.tx.data==tx.data,"calldata preserved through signing");
  check(Transaction::from_json(decoded.to_json()).data==tx.data,"transaction JSON round trip preserved");
 }
 check(Transaction::from_json({{"data","0x"},{"input","0x"}}).data.empty(),"equivalent empty aliases accepted");
 Block block;check_size(block);
 check(!block.to_json().contains("withdrawals"),"pre-withdrawal block omits withdrawals");
 block.header.base_fee.reset();check_size(block);
 block.header.base_fee=1000000000;block.header.extra_data=Bytes(32,0xab);check_size(block);
 Header uncle;uncle.coinbase=recipient;block.uncles.push_back(uncle);check_size(block);
 for(unsigned type=0;type<=4;++type){
  Transaction tx;tx.type=type;tx.to=recipient;tx.data=Bytes(60,0xab);
  block.transactions.push_back(SignedTransaction::sign(tx,key));check_size(block);
 }
 block.header.withdrawals_root=withdrawals_root(Json::array());
 check_size(block);
 for(bool full:{false,true}){
  const auto json=block.to_json(full);
  check(json.contains("withdrawalsRoot")&&json.contains("withdrawals"),"withdrawals root requires withdrawals array even when empty");
  check(json.at("withdrawals").is_array()&&json.at("withdrawals").empty(),"empty withdrawals explicitly serialized");
 }
 block.withdrawals=Json::array({{{"index","0x0"},{"validatorIndex","0x1"},{"address",recipient},{"amount","0x2"}}});
 block.header.withdrawals_root=withdrawals_root(block.withdrawals);check_size(block);
 check(block.to_json().at("withdrawals")==block.withdrawals,"nonempty withdrawals preserved");
 const auto size=block.to_json().at("size");block.producer_signature=Bytes(65,0xab);
 check(block.to_json().at("size")==size,"producer proof excluded from execution RLP size");
 check_size(block);
 std::cout<<checks<<" JSON serialization checks passed\n";
 return 0;
}catch(const std::exception& e){std::cerr<<"After "<<checks<<" checks: "<<e.what()<<'\n';return 1;}}
