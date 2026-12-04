#include "nano/client.hpp"
#include "nano/http.hpp"
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>
#include <unistd.h>
using namespace nano;
namespace {
unsigned checks=0;
void check(bool value,const char* why){++checks;if(!value)throw std::runtime_error(why);}
Json load(const std::filesystem::path& path){Json j;std::ifstream input(path);if(!input)throw std::runtime_error("missing fixture: "+path.string());input>>j;return j;}
struct Serving{HttpServer& server;std::thread thread;explicit Serving(HttpServer& value):server(value),thread([&]{server.run();}){}~Serving(){server.stop();thread.join();}};
}
int main(){try{
 const auto source=std::filesystem::path(NANO_TEST_SOURCE);auto validator=load(source/"examples/validator.json");
 for(const auto* name:{"mainnet","testnet"}){
  auto spec=load(source/(std::string("genesis/")+name+".json"));auto g=Genesis::from_json(spec);
  check(g.bft_version==1&&g.pos_signature_version==1,"distributed PoS profile requires BFT");
  check(g.staking_contract==address(create_address(g.bootstrap_validator,0)),"staking address binds bootstrap nonce zero");
  auto previous=spec;previous["config"].erase("bftVersion");check(Genesis::from_json(previous).block.header.hash()!=g.block.header.hash(),"BFT changes genesis commitment");
  if(std::string(name)=="testnet")check(quantity(validator.at("chain_id"))==g.chain_id&&unhex(validator.at("genesis_hash"))==g.block.header.hash(),"example validator pins current BFT genesis");
 }
 auto node=load(source/"examples/node.json");check(node.at("bft").at("key_env")=="VALIDATOR_KEY"&&!node.at("bft").at("journal").get<std::string>().empty(),"node example uses durable BFT reactor");
 auto root=std::filesystem::temp_directory_path()/("nano-bft-defaults-"+std::to_string(getpid()));struct Cleanup{std::filesystem::path root;~Cleanup(){std::filesystem::remove_all(root);}} cleanup{root};std::filesystem::create_directories(root);
 auto key=bytes(Int(1),32);auto signer=public_address(public_key(key));auto spec=load(source/"genesis/testnet.json");spec["config"]["bootstrapValidator"]=signer;spec["config"]["stakingContract"]=create_address(signer,0);spec["alloc"]=Json{{signer,{{"balance","0x3635c9adc5dea00000"}}}};auto genesis=Genesis::from_json(spec);
 auto file=root/"genesis.json";std::ofstream(file)<<spec.dump(2);
 Blockchain remote(root/"remote",genesis);Rpc api(remote);HttpServer server(api,"127.0.0.1",0);Serving serving(server);
 Json config={{"validator_key",hex(key)},{"chain_id",quantity(genesis.chain_id)},{"genesis_hash",hex(genesis.block.header.hash())},{"genesis_file",file.string()},{"verification_db",(root/"verification").string()},{"signing_db",(root/"signing").string()},{"nodes",Json::array({"http://127.0.0.1:"+std::to_string(server.port())})},{"max_retries",1},{"bft_version",1}};
 Transaction tx;tx.chain_id=genesis.chain_id;tx.gas=21000;tx.gas_price=2000000000;tx.value=7;tx.to="0x00000000000000000000000000000000000000aa";auto signed_tx=SignedTransaction::sign(tx,key);check(remote.submit(signed_tx),"remote pending transfer admitted");
 auto once=[&](const Json& settings){std::ostringstream output;auto* old=std::cout.rdbuf(output.rdbuf());try{int code=run_validator(settings,true);std::cout.rdbuf(old);check(code==0,"BFT one-shot exits successfully");return Json::parse(output.str());}catch(...){std::cout.rdbuf(old);throw;}};
 auto result=once(config);check(result.at("consensus")=="bft"&&result.at("quorumFinalized")==true,"client completes actual native BFT round");
 check(remote.tip().header.number==1&&remote.store().certificate_at(1).has_value(),"remote stores certified block");auto receipt=remote.store().receipt(signed_tx.hash());check(receipt&&receipt->success&&remote.state().get(*tx.to).balance==7,"BFT client includes remote pending transaction");
 auto bad=config;bad["genesis_hash"]=hex(Bytes(32));bad["verification_db"]=(root/"must-not-open").string();bool refused=false;try{once(bad);}catch(const std::exception&){refused=true;}check(refused&&!std::filesystem::exists(root/"must-not-open"),"incorrect pin refused before opening signer state");
 std::this_thread::sleep_for(std::chrono::milliseconds(1100));once(config);check(remote.tip().header.number==2&&remote.audit().at("verified")==true,"client resumes durable BFT journal and certified history");
 auto old=api.handle({{"jsonrpc","2.0"},{"id",1},{"method","nno_startValidating"},{"params",Json::array()}});check(old.contains("error"),"legacy unilateral validation cannot bypass BFT");
 std::cout<<Json{{"scenario","distributed-bft-defaults"},{"checks",checks},{"passed",true},{"productionQualified",false}}.dump()<<std::endl;return 0;
}catch(const std::exception& e){std::cerr<<"BFT defaults: "<<e.what()<<std::endl;return 1;}}
