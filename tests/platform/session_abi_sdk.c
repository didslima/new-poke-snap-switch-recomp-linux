/* SPDX-License-Identifier: MIT
 * Test-only, see session_abi_main.c: the three `sdk` symbols and the ABI reference. */
extern char snap_runtime_abi_3;
const unsigned long long sdk_fn_addrs = 0, sdk_fn_ptrs = 0, sdk_fn_count = 0;
char *snap_session_abi_ref_sdk(void) { return &snap_runtime_abi_3; }
