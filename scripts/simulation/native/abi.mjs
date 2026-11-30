// ABI encoding only; execution and signature verification stay in C++/the EVM.
import {createRequire} from 'node:module';
import {readFileSync} from 'node:fs';
const require=createRequire(import.meta.url);
const {Interface}=require(process.env.NANO_ETHERS_MODULE || '../../../.deps/bridge/node_modules/ethers');
const request=JSON.parse(readFileSync(0,'utf8'));
const abi=JSON.parse(readFileSync(request.artifact,'utf8')).abi;
process.stdout.write(new Interface(abi).encodeFunctionData(request.method,request.args));
