// The steps that isolate a service. They run in the child, between clone and exec.
//
// The daemon has several threads, but the child contains only the one that called
// clone(). If another thread held the malloc lock at that moment, it stays locked in
// the child for ever. So nothing here may allocate memory or use locks: every function
// is limited to plain system calls on data that was prepared before the clone.
#pragma once

#include <linux/filter.h>

#include <vector>

namespace nexus::sandbox {

// Each returns 0, or -1 with errno set.
int enter_filesystem(const char* rootfs, bool private_proc);  // rootfs may be null
int bring_up_loopback();
int drop_capabilities();
int install_filter(const sock_filter* code, unsigned short length);

// Runs as process 1 of a new pid namespace and never returns.
[[noreturn]] void run_init(int child);

// Builds (in the parent) a seccomp program that refuses dangerous system calls.
std::vector<sock_filter> build_filter();

}  // namespace nexus::sandbox
