//go:build linux

package main

import (
	"os"
	"strconv"
	"strings"
	"syscall"
)

func makeSocketpair() [2]int {
	fds, err := syscall.Socketpair(syscall.AF_UNIX, syscall.SOCK_STREAM|syscall.SOCK_NONBLOCK|syscall.SOCK_CLOEXEC, 0)
	check(err)
	return fds
}

func currentRSS() int64 {
	status, err := os.ReadFile("/proc/self/status")
	check(err)
	for _, line := range strings.Split(string(status), "\n") {
		if strings.HasPrefix(line, "VmRSS:") {
			value, err := strconv.ParseInt(strings.Fields(line)[1], 10, 64)
			check(err)
			return value * 1024
		}
	}
	panic("VmRSS missing")
}

func raiseNofileLimit() {
	var lim syscall.Rlimit
	if syscall.Getrlimit(syscall.RLIMIT_NOFILE, &lim) == nil {
		const cap = uint64(65536)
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
