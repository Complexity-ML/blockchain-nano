Native blockchain simulation

Python controls virtual transport, clock, partitions, process crashes and message delivery. The C++ worker calls the existing Blockchain, BftReactor and RPC implementations. No consensus or execution is reimplemented in Python.

Requirements: pandas, pyarrow, C++20 compiler and an existing compatible nano_core build with the nano-rpc-tests link command.

From the repository, set NANO_SIM_OUTPUT to a local output directory, NANO_SOURCE_PARQUET to the source archive, and NANO_NATIVE_BUILD to the existing CMake build directory. These environment variables are optional; defaults match the local Dev setup.

python3 scripts/simulation/native/prepare.py
NANO_SIM_SEED=42 python3 scripts/simulation/native/simulate.py

prepare.py verifies and extracts archived source, checks it against the repository, refreshes the existing core build and links the thin worker. simulate.py records native results in Parquet and JSON under NANO_SIM_OUTPUT. Only public synthetic test keys are used.

Covered: real staking contract setup; four Shanghai/BFT nodes; signed transfer; 15-minute virtual 2/2 partition; 3/1 partition; healing via certified blocks; SIGKILL and durable reopen; packet loss, delays and duplicates; invalid certificates; complete block history comparison and native replay audits.

Valid certificates may contain different quorum subsets. Block bodies must agree and every persisted certificate is validated by the native audit.

This does not qualify libp2p/WAN, Beacon lifecycle, bridge, migrations, disk/memory saturation, remote CI or independent security review. No physical energy measurement is claimed.

The full local results, Parquet archive, databases, binaries and traces are not committed.

Validator lifecycle and stopped recovery:
Set NANO_ETHERS_MODULE to an installed ethers v6 module (ABI encoding only).
python3 scripts/simulation/native/lifecycle.py
NANO_SIM_SEED=42 NANO_SIM_NIL_PROOF=1 python3 scripts/simulation/native/lifecycle.py

The lifecycle driver starts at genesis, deploys the actual NanoStaking bytecode,
and executes registrations, signed double-vote penalties, challenge-window
withdrawals and re-registration. It compares native vote hashes against the
contract, rejects malformed/foreign/replayed evidence, and verifies stopped
physical copies of both the chain and signer journal before restoring to a new
path. The original signer stays stopped after backup; this does not authorize
restoring an older signing journal after the key signed newer votes elsewhere.
