//go:build darwin

package main

/*
#include <mach/mach.h>
static uint64_t darwin_rss(void) {
    mach_task_basic_info_data_t info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) {
        return 0;
    }
    return info.resident_size;
}
*/
import "C"

import "syscall"

func makeSocketpair() [2]int {
	fds, err := syscall.Socketpair(syscall.AF_UNIX, syscall.SOCK_STREAM, 0)
	check(err)
	for _, fd := range fds {
		syscall.CloseOnExec(fd)
		check(syscall.SetNonblock(fd, true))
		check(syscall.SetsockoptInt(fd, syscall.SOL_SOCKET, syscall.SO_NOSIGPIPE, 1))
	}
	return fds
}

func currentRSS() int64 {
	v := int64(C.darwin_rss())
	if v <= 0 {
		panic("darwin_rss failed")
	}
	return v
}

func raiseNofileLimit() {
	var lim syscall.Rlimit
	if syscall.Getrlimit(syscall.RLIMIT_NOFILE, &lim) == nil {
		const cap = uint64(10240)
		target := cap
		if lim.Max < target {
			target = lim.Max
		}
		if lim.Cur < target {
			lim.Cur = target
			_ = syscall.Setrlimit(syscall.RLIMIT_NOFILE, &lim)
		}
	}
}
