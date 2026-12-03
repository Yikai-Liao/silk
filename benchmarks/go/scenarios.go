package main

import (
	"container/heap"
	"encoding/binary"
	"errors"
	"io"
	"math"
	"net"
	"sort"
	"sync"
	"sync/atomic"
	"time"
)

const (
	groupRecords = 1 << 20
	groupBuckets = 2048
	groupShards  = 128
	rpcStreams   = 64
	rpcTurns     = 64
	rpcProbes    = 8
	rpcBroken    = 4
	rpcCredits   = 8
	maxPayload   = 8192
)

type event struct {
	key, delta uint32
}

type aggregate struct {
	count, sum uint64
}

func aggregateEvent(bucket *aggregate, delta uint32) {
	if delta&7 == 0 {
		return
	}
	bucket.count++
	if delta%31 == 0 {
		bucket.sum += hashes(uint64(delta), 80) & 0xffff
	} else {
		bucket.sum += uint64(delta)
	}
}

func parallelJobs(count, threads int, job func(int)) {
	tiled[uint64](count, 4, threads, func(low, high int) uint64 {
		for i := low; i < high; i++ {
			job(i)
		}
		return 0
	})
}

func groupTop(threads int) measurement {
	rows := make([]event, groupRecords)
	reference := make([]aggregate, groupBuckets)
	partials := make([]aggregate, groupShards*groupBuckets)
	output := make([]aggregate, groupBuckets)
	timings := make([]float64, groupShards)
	for i := range rows {
		value := mix(uint64(i))
		buckets := uint64(16)
		if value&7 == 0 {
			buckets = groupBuckets
		}
		key, delta := uint32((value>>20)%buckets), uint32(value>>32)
		rows[i] = event{key, delta}
		aggregateEvent(&reference[key], delta)
	}
	start := time.Now()
	parallelJobs(groupShards, threads, func(shard int) {
		began := time.Now()
		private := partials[shard*groupBuckets:][:groupBuckets]
		for _, row := range rows[shard*(groupRecords/groupShards):][:groupRecords/groupShards] {
			aggregateEvent(&private[row.key], row.delta)
		}
		timings[shard] = float64(time.Since(began).Nanoseconds()) / 1000
	})
	parallelJobs(groupBuckets/16, threads, func(tile int) {
		lo := tile * 16
		for shard := 0; shard < groupShards; shard++ {
			for i, part := range partials[shard*groupBuckets+lo:][:16] {
				output[lo+i].count += part.count
				output[lo+i].sum += part.sum
			}
		}
	})
	leaders := topBuckets{values: output, ids: make([]int, 0, 32)}
	for i := range output {
		if len(leaders.ids) < cap(leaders.ids) {
			heap.Push(&leaders, i)
		} else if higher(output, i, leaders.ids[0]) {
			leaders.ids[0] = i
			heap.Fix(&leaders, 0)
		}
	}
	order := leaders.ids
	sort.Slice(order, func(a, b int) bool { return higher(output, order[a], order[b]) })
	elapsed := time.Since(start).Seconds()
	for i := range output {
		require(output[i] == reference[i])
	}
	expected := make([]int, groupBuckets)
	for i := range expected {
		expected[i] = i
	}
	sort.Slice(expected, func(a, b int) bool { return higher(reference, expected[a], expected[b]) })
	var checksum uint64
	for i, index := range order[:32] {
		require(index == expected[i])
		checksum = mix(checksum ^ output[index].sum ^ uint64(index))
	}
	return measurement{groupRecords / elapsed, quantile(timings, .95), checksum, groupShards}
}

type topBuckets struct {
	values []aggregate
	ids    []int
}

func (heap topBuckets) Len() int           { return len(heap.ids) }
func (heap topBuckets) Less(i, j int) bool { return higher(heap.values, heap.ids[j], heap.ids[i]) }
func (heap topBuckets) Swap(i, j int)      { heap.ids[i], heap.ids[j] = heap.ids[j], heap.ids[i] }
func (heap *topBuckets) Push(value any)    { heap.ids = append(heap.ids, value.(int)) }
func (heap *topBuckets) Pop() any {
	last := len(heap.ids) - 1
	value := heap.ids[last]
	heap.ids = heap.ids[:last]
	return value
}

func higher(values []aggregate, a, b int) bool {
	if values[a].count == values[b].count {
		return a < b
	}
	return values[a].count > values[b].count
}

func require(ok bool) {
	if !ok {
		panic("scenario invariant failed")
	}
}

func quantile(values []float64, fraction float64) float64 {
	require(len(values) != 0)
	sort.Float64s(values)
	return values[int(math.Ceil(float64(len(values))*fraction))-1]
}

func payloadLength(id uint32) int {
	sizes := [8]int{128, 192, 512, 1024, 2048, 4096, 1024, maxPayload}
	return sizes[mix(uint64(id))&7]
}

func payloadMarker(id uint32, i int) byte { return byte(i*3 + int(id)*19) }

func response(id uint32, data []byte) uint32 {
	var sum uint64
	for i, value := range data {
		require(value == payloadMarker(id, i))
		sum += uint64(value)
	}
	work := 400
	if mix(uint64(id))%11 == 0 {
		work = 12000
	}
	return uint32(hashes(sum^uint64(id), work))
}

func sendRequest(conn *net.TCPConn, id uint32, buffer []byte, truncated bool) {
	var header [8]byte
	body := buffer[:payloadLength(id)]
	binary.BigEndian.PutUint32(header[:4], id)
	binary.BigEndian.PutUint32(header[4:], uint32(len(body)))
	for i := range body {
		body[i] = payloadMarker(id, i)
	}
	writeAll(conn, header[:3])
	writeAll(conn, header[3:])
	writeAll(conn, body[:len(body)/3])
	if !truncated {
		writeAll(conn, body[len(body)/3:])
	}
}

func (run *rpcRun) serve(conn *net.TCPConn, link int) {
	defer conn.Close()
	var word [4]byte
	if link >= rpcStreams && link < rpcStreams+rpcProbes {
		for i := 0; i < rpcTurns; i++ {
			_, err := io.ReadFull(conn, word[:])
			check(err)
			writeAll(conn, word[:])
		}
		return
	}
	var buffer [maxPayload]byte
	for i := 0; i < rpcTurns; i++ {
		var header [8]byte
		_, err := io.ReadFull(conn, header[:])
		check(err)
		id := binary.BigEndian.Uint32(header[:4])
		size := int(binary.BigEndian.Uint32(header[4:]))
		require(int(id) == link*rpcTurns+i && size == payloadLength(id))
		_, err = io.ReadFull(conn, buffer[:size])
		if link >= rpcStreams+rpcProbes {
			require(i == 0 && errors.Is(err, io.ErrUnexpectedEOF))
			run.rejected.Add(1)
			run.finish()
			return
		}
		check(err)
		binary.BigEndian.PutUint32(word[:], response(id, buffer[:size]))
		writeAll(conn, word[:])
	}
}

type rpcRun struct {
	started  time.Time
	finished atomic.Int64
	rejected atomic.Int64
	elapsed  time.Duration
	expected []uint32
	probes   [rpcProbes][rpcTurns]float64
}

func (run *rpcRun) client(conn *net.TCPConn, link int) {
	defer conn.Close()
	if link >= rpcStreams && link < rpcStreams+rpcProbes {
		var word [4]byte
		for i := 0; i < rpcTurns; i++ {
			release := run.started.Add(time.Duration(i) * time.Millisecond)
			time.Sleep(time.Until(release))
			binary.BigEndian.PutUint32(word[:], uint32(i))
			writeAll(conn, word[:])
			_, err := io.ReadFull(conn, word[:])
			check(err)
			require(binary.BigEndian.Uint32(word[:]) == uint32(i))
			run.probes[link-rpcStreams][i] = float64(time.Since(release).Nanoseconds()) / 1000
		}
		return
	}
	var buffer [maxPayload]byte
	if link >= rpcStreams+rpcProbes {
		sendRequest(conn, uint32(link*rpcTurns), buffer[:], true)
		check(conn.CloseWrite())
		return
	}
	for first := 0; first < rpcTurns; first += rpcCredits {
		for i := first; i < first+rpcCredits; i++ {
			sendRequest(conn, uint32(link*rpcTurns+i), buffer[:], false)
		}
		for i := first; i < first+rpcCredits; i++ {
			var word [4]byte
			_, err := io.ReadFull(conn, word[:])
			check(err)
			require(binary.BigEndian.Uint32(word[:]) == run.expected[link*rpcTurns+i])
		}
	}
	run.finish()
}

func (run *rpcRun) finish() {
	if run.finished.Add(1) == rpcStreams+rpcBroken {
		run.elapsed = time.Since(run.started)
	}
}

func fragmentedRPC() measurement {
	listener, err := net.ListenTCP("tcp4", &net.TCPAddr{IP: net.ParseIP("127.0.0.1")})
	check(err)
	const total = rpcStreams * rpcTurns
	var connections [rpcStreams + rpcProbes + rpcBroken][2]*net.TCPConn
	for i := range connections {
		client, err := net.DialTCP("tcp4", nil, listener.Addr().(*net.TCPAddr))
		check(err)
		server, err := listener.AcceptTCP()
		check(err)
		check(client.SetNoDelay(true))
		check(server.SetNoDelay(true))
		connections[i] = [2]*net.TCPConn{client, server}
	}
	check(listener.Close())
	run := rpcRun{expected: make([]uint32, total)}
	var payload [maxPayload]byte
	for i := range run.expected {
		id := uint32(i)
		body := payload[:payloadLength(id)]
		for j := range body {
			body[j] = payloadMarker(id, j)
		}
		run.expected[i] = response(id, body)
	}

	var tasks sync.WaitGroup
	run.started = time.Now()
	for link, pair := range connections {
		tasks.Add(2)
		go func() {
			defer tasks.Done()
			run.serve(pair[1], link)
		}()
		go func() {
			defer tasks.Done()
			run.client(pair[0], link)
		}()
	}
	tasks.Wait()
	require(run.finished.Load() == rpcStreams+rpcBroken && run.rejected.Load() == rpcBroken)
	ticks := min(rpcTurns, int((run.elapsed+time.Millisecond-1)/time.Millisecond))
	var observations []float64
	for _, row := range run.probes {
		observations = append(observations, row[:ticks]...)
	}
	return measurement{total / run.elapsed.Seconds(), quantile(observations, .99), total, len(observations)}
}
