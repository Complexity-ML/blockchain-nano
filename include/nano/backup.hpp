#pragma once
namespace nano {
// Stopped-node backup and verified restore of a validator's chain and BFT
// signing journal as one coupled unit. See `nano --help`.
int backup_command(int argc, char** argv);
int restore_command(int argc, char** argv);
} // namespace nano
