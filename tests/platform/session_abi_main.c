/* SPDX-License-Identifier: MIT
 * Test-only: an x86-64 object that passes host/linux/preflight_linux.cpp's AOT archive check (the six `main` symbols, one undefined reference to
 * the runtime ABI marker). It is archived with `ar` by CMake and never linked; tests/platform/session_lifecycle_linux_test.cpp defines the real symbols. */
extern char snap_runtime_abi_3;
const unsigned long long main_fn_addrs = 0, main_fn_ptrs = 0, main_fn_count = 0, main_import_names = 0, main_import_stub_addrs = 0, main_import_count = 0;
char *snap_session_abi_ref(void) { return &snap_runtime_abi_3; }
