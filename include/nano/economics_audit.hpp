#pragma once
namespace nano {
// Offline, read-only check of the supply and staking equations block by block.
int economics_audit_command(int argc, char** argv);
} // namespace nano
