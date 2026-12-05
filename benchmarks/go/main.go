package main

import (
	"fmt"
	"io"
	"math"
	"net"
	"os"
	"runtime"
	"sort"
	"strconv"
	"sync"
	"sync/atomic"
	"time"
)

const turns = 128
const pings = 200000

type measurement struct {
	primary, secondary float64
	checksum           uint64
	observations       int
}

func check(err error) {
	if err != nil {
		panic(err)
	}
}

func mix(x uint64) uint64 {
	x += 0x9e3779b97f4a7c15
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9
	x = (x ^ (x >> 27)) * 0x94d049bb133111eb
	return x ^ (x >> 31)
}

//go:noinline
func hashes(x uint64, iterations int) uint64 {
	for i := 0; i < iterations; i++ {
		x = mix(x)
	}
	return x
}

func coroLeaf(x uint64) uint64 {
	runtime.Gosched()
	return mix(x)
}

func coroMicro() measurement {
	const tasks = 50000
	results := make([]uint64, tasks)
	var wg sync.WaitGroup
	wg.Add(tasks)
	start := time.Now()
	for i := 0; i < tasks; i++ {
		go func(idx int) {
			defer wg.Done()
			a := coroLeaf(uint64(idx))
			results[idx] = coroLeaf(a ^ 0x55aa55aa)
		}(i)
	}
	wg.Wait()
	elapsed := float64(time.Since(start).Nanoseconds())
	var checksum uint64
	for _, v := range results {
		checksum += v
	}
	return measurement{elapsed / tasks, 1e9 * tasks / elapsed, checksum, tasks}
}

func tiled[T float32 | uint64](length, grain, threads int, work func(int, int) T) T {
	var next atomic.Int64
	sums := make([]T, threads)
	var workers sync.WaitGroup
	for worker := 0; worker < threads; worker++ {
		workers.Add(1)
		go func() {
			defer workers.Done()
			var local T
			for {
				first := int(next.Add(int64(grain))) - grain
				if first >= length {
					break
				}
				local += work(first, min(first+grain, length))
			}
			sums[worker] = local
		}()
	}
	workers.Wait()
	var total T
	for _, value := range sums {
		total += value
	}
	return total
}

//go:noinline
func sumSquares(x []float32) float32 {
	var sum float32
	for _, value := range x {
		sum += value * value
	}
	return sum
}

func cpu(workload, threads int) measurement {
	switch workload {
	case 1:
		x := make([]float32, 512)
		for i := range x {
			x[i] = float32(i%17) / 16
		}
		var total float64
		start := time.Now()
		for i := 0; i < 100000; i++ {
			total += float64(sumSquares(x))
		}
		return measurement{float64(time.Since(start).Nanoseconds()) / 100000, 0, uint64(total * 256), 0}
	case 2:
		const n = 1 << 24
		x, y := make([]float32, n), make([]float32, n)
		for i := range x {
			x[i], y[i] = float32(i%17)/16, float32(i%13)/16
		}
		start := time.Now()
		sum := tiled(n, 65536, threads, func(first, last int) float32 {
			var partial [8]float32
			a, b := x[first:last], y[first:last]
			for i := 0; i < len(a); i += 8 {
				partial[0] += a[i+0] * b[i+0]
				partial[1] += a[i+1] * b[i+1]
				partial[2] += a[i+2] * b[i+2]
				partial[3] += a[i+3] * b[i+3]
				partial[4] += a[i+4] * b[i+4]
				partial[5] += a[i+5] * b[i+5]
				partial[6] += a[i+6] * b[i+6]
				partial[7] += a[i+7] * b[i+7]
			}
			var total float32
			for _, value := range partial {
				total += value
			}
			return total
		})
		elapsed := float64(time.Since(start).Nanoseconds())
		if math.Abs(float64(sum)-3145727.8125) > 2 {
			panic("incorrect dot product")
		}
		return measurement{elapsed / 1e6, 8 * n / elapsed, uint64(sum), 0}
	default:
		order := make([]int, 4096)
		work := make([]int, 4096)
		for i := range order {
			order[i], work[i] = i, 20
		}
		rng := uint64(817426)
		for i := len(order) - 1; i > 0; i-- {
			rng = mix(rng)
			j := int(rng % uint64(i+1))
			order[i], order[j] = order[j], order[i]
		}
		for _, i := range order[:205] {
			work[i] = 50000
		}
		start := time.Now()
		result := tiled(len(work), 16, threads, func(first, last int) uint64 {
			var total uint64
			for i := first; i < last; i++ {
				total += hashes(uint64(i), work[i])
			}
			return total
		})
		return measurement{float64(time.Since(start).Nanoseconds()) / 1e6, 0, result, 0}
	}
}

type connection struct {
	left, right net.Conn
	samples     []float64
}

func openSocket(fd int) net.Conn {
	file := os.NewFile(uintptr(fd), "socketpair")
	conn, err := net.FileConn(file)
	check(err)
	check(file.Close())
	return conn
}

func writeAll(conn net.Conn, bytes []byte) {
	for len(bytes) > 0 {
		count, err := conn.Write(bytes)
		check(err)
		bytes = bytes[count:]
	}
}

func networking(workload, hashCount int) measurement {
	load, count := 512, 512
	if workload == 5 {
		load, count = 256, 264
	}
	links := make([]connection, count)
	for i := range links {
		fds := makeSocketpair()
		links[i] = connection{left: openSocket(fds[0]), right: openSocket(fds[1])}
	}
	var expected [256]byte
	if workload == 5 {
		for i := range expected {
			expected[i] = byte(hashes(uint64(i), hashCount))
		}
	}
	var endpoints sync.WaitGroup
	var finished atomic.Int64
	var elapsed float64
	start := time.Now()
	for i := range links {
		link := &links[i]
		probe := i >= load
		size, repeats := 64, turns
		if workload == 4 {
			repeats = pings / count
			if i < pings%count {
				repeats++
			}
		} else if !probe {
			size = 128
		}
		if probe || workload == 4 {
			link.samples = make([]float64, repeats)
		}
		endpoints.Add(2)
		go func() {
			defer endpoints.Done()
			defer link.right.Close()
			var bytes [128]byte
			for i := 0; i < repeats; i++ {
				_, err := io.ReadFull(link.right, bytes[:size])
				check(err)
				if workload == 5 && !probe {
					bytes[0] = byte(hashes(uint64(bytes[0]), hashCount))
				}
				writeAll(link.right, bytes[:64])
			}
		}()
		go func() {
			defer endpoints.Done()
			defer link.left.Close()
			var bytes [128]byte
			for i := 0; i < repeats; i++ {
				if probe {
					time.Sleep(time.Millisecond)
				}
				bytes[0] = byte(i)
				measured := workload == 4 || probe && finished.Load() < int64(load)
				started := time.Now()
				writeAll(link.left, bytes[:size])
				_, err := io.ReadFull(link.left, bytes[:64])
				check(err)
				latency := float64(time.Since(started).Nanoseconds()) / 1000
				target := byte(i)
				if workload == 5 && !probe {
					target = expected[i%len(expected)]
				}
				if bytes[0] != target {
					panic("invalid ping-pong response")
				}
				if measured {
					link.samples[i] = latency
				}
			}
			if !probe && finished.Add(1) == int64(load) {
				elapsed = time.Since(start).Seconds()
			}
		}()
	}
	endpoints.Wait()
	var samples []float64
	for _, link := range links {
		for _, latency := range link.samples {
			if latency > 0 {
				samples = append(samples, latency)
			}
		}
	}
	sort.Float64s(samples)
	total, p := pings, 0.5
	if workload == 5 {
		total, p = load*turns, 0.99
	}
	if len(samples) == 0 || workload == 4 && len(samples) != pings {
		panic("missing latency observations")
	}
	return measurement{float64(total) / elapsed, samples[int(math.Ceil(float64(len(samples))*p))-1], uint64(total), len(samples)}
}

func memory() measurement {
	const count = 50000
	time.Sleep(time.Millisecond)
	before := currentRSS()
	var registered sync.WaitGroup
	registered.Add(count)
	for i := 0; i < count; i++ {
		go func() {
			registered.Done()
			time.Sleep(time.Hour)
		}()
	}
	registered.Wait()
	time.Sleep(100 * time.Millisecond)
	return measurement{float64(currentRSS()-before) / count, 0, count, count}
}

func argument(i int) int {
	value, err := strconv.Atoi(os.Args[i])
	check(err)
	return value
}

func main() {
	workload, threads, samples, hashCount := argument(1), argument(3), argument(4), argument(5)
	runtime.GOMAXPROCS(threads)
	if workload == 4 || workload == 5 || workload == 9 {
		raiseNofileLimit()
	}
	for i := 0; i < samples; i++ {
		var sample measurement
		if workload == 0 {
			sample = coroMicro()
		} else if workload <= 3 {
			sample = cpu(workload, threads)
		} else if workload == 7 {
			sample = memory()
		} else if workload == 8 {
			sample = groupTop(threads)
		} else if workload == 9 {
			sample = fragmentedRPC()
		} else {
			sample = networking(workload, hashCount)
		}
		fmt.Printf("%.12f,%.12f,%d,%d,0,0\n", sample.primary, sample.secondary, sample.checksum, sample.observations)
	}
}
