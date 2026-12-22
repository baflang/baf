package main

import (
	"fmt"
	"os"
	"runtime"
	"runtime/debug"
	"slices"
	"strconv"
	"time"
)

const (
	mib          = 1024 * 1024
	pageBytes    = 4096
	churnBytes   = 256 * 1024
	treeDepth    = 9
	nodesPerTree = (1 << (treeDepth + 1)) - 1
	nodeBytes    = 32
)

type node struct {
	left, right *node
	key, value  int64
}

type liveHeap struct {
	trees    []*node
	buffers  [][]byte
	pointers []*int64
}

func makeTree(depth int, key int64) *node {
	tree := &node{key: key, value: key % 251}
	if depth > 0 {
		tree.left = makeTree(depth-1, key)
		tree.right = makeTree(depth-1, key)
	}
	return tree
}

func makeBuffer(size, key int) []byte {
	buffer := make([]byte, size)
	for i := 0; i < size; i += pageBytes {
		buffer[i] = byte(key%251 + 1)
	}
	return buffer
}

func makeLiveHeap(shape string, liveMiB int) liveHeap {
	switch shape {
	case "graph":
		trees := make([]*node, liveMiB*mib/(nodesPerTree*nodeBytes+8))
		for i := range trees {
			trees[i] = makeTree(treeDepth, int64(i)+1)
		}
		return liveHeap{trees: trees}
	case "pointers":
		pointers := make([]*int64, liveMiB*mib/8)
		referent := int64(42)
		for i := range pointers {
			pointers[i] = &referent
		}
		return liveHeap{pointers: pointers}
	default:
		buffers := make([][]byte, liveMiB)
		for i := range buffers {
			buffers[i] = makeBuffer(mib, i)
		}
		return liveHeap{buffers: buffers}
	}
}

func sumTree(tree *node) int64 {
	if tree == nil {
		return 0
	}
	return tree.key + tree.value + sumTree(tree.left) + sumTree(tree.right)
}

func verifyLiveHeap(heap liveHeap) {
	for i, tree := range heap.trees {
		key := int64(i) + 1
		if sumTree(tree) != nodesPerTree*(key+key%251) {
			panic("live tree checksum mismatch")
		}
	}
	for i, buffer := range heap.buffers {
		for offset := 0; offset < len(buffer); offset += pageBytes {
			if buffer[offset] != byte(i%251+1) {
				panic("live buffer checksum mismatch")
			}
		}
	}
	for _, p := range heap.pointers {
		if *p != 42 {
			panic("live pointer array checksum mismatch")
		}
	}
}

type timerStats struct {
	wakes   int
	maxLate time.Duration
}

func probeTimer(ready chan<- struct{}, done <-chan struct{}, result chan<- timerStats) {
	close(ready)
	var stats timerStats
	for {
		started := time.Now()
		time.Sleep(time.Millisecond)
		stats.wakes++
		stats.maxLate = max(stats.maxLate, time.Since(started)-time.Millisecond)
		select {
		case <-done:
			result <- stats
			return
		default:
		}
	}
}

func measurePauses(pauses []time.Duration, mode string, heap liveHeap, stats *debug.GCStats) int64 {
	debug.ReadGCStats(stats)
	previous := stats.NumGC
	if mode == "forced" {
		for i := range pauses {
			time.Sleep(2 * time.Millisecond)
			runtime.GC()
			debug.ReadGCStats(stats)
			if stats.NumGC <= previous || len(stats.Pause) == 0 || stats.Pause[0] <= 0 {
				panic("expected a timed collection")
			}
			pauses[i] = stats.Pause[0]
			previous = stats.NumGC
		}
		return 0
	}

	var recent [8][]byte
	allocations := 0
	for sample := 0; sample < len(pauses); {
		if mode == "mutate" {
			tree := allocations % len(heap.trees)
			heap.trees[tree].left = makeTree(treeDepth-1, int64(tree)+1)
		}
		recent[allocations%len(recent)] = makeBuffer(churnBytes, allocations)
		allocations++

		debug.ReadGCStats(stats)
		completed := stats.NumGC - previous
		if completed < 0 || completed > int64(len(stats.Pause)) {
			panic("missed GC pause history")
		}
		// The history is newest first. Collect the first requested cycles in order.
		for i := completed - 1; i >= 0 && sample < len(pauses); i-- {
			if stats.Pause[i] <= 0 {
				panic("expected a positive GC pause")
			}
			pauses[sample] = stats.Pause[i]
			sample++
		}
		previous = stats.NumGC
		if allocations%16 == 0 || sample == len(pauses) {
			time.Sleep(10 * time.Microsecond)
		}
	}
	if recent[(allocations-1)%len(recent)][0] != byte((allocations-1)%251+1) {
		panic("churn buffer checksum mismatch")
	}
	runtime.KeepAlive(recent)
	return int64(allocations) * churnBytes
}

func main() {
	args := os.Args
	if len(args) < 3 || len(args) > 5 || (args[1] != "graph" && args[1] != "bytes" && args[1] != "pointers") {
		panic("usage: gc_pause graph|bytes|pointers live_mib [collections [auto|forced|mutate]]")
	}
	liveMiB, err := strconv.Atoi(args[2])
	if err != nil || liveMiB < 1 || liveMiB > int(^uint(0)>>1)/mib {
		panic("live_mib must be a positive size in MiB")
	}
	samples := 5
	if len(args) >= 4 {
		samples, err = strconv.Atoi(args[3])
		if err != nil || samples < 1 {
			panic("collections must be a positive integer")
		}
	}
	mode := "auto"
	if len(args) == 5 {
		mode = args[4]
		if mode != "auto" && mode != "forced" && (mode != "mutate" || args[1] != "graph") {
			panic("collection mode must be auto, forced, or mutate (graph only)")
		}
	}

	pauses := make([]time.Duration, samples)
	var stats debug.GCStats
	debug.ReadGCStats(&stats) // Reserve the history buffers before measuring.
	heap := makeLiveHeap(args[1], liveMiB)
	runtime.GC()
	var mem runtime.MemStats
	runtime.ReadMemStats(&mem)

	ready := make(chan struct{})
	done := make(chan struct{})
	timer := make(chan timerStats)
	go probeTimer(ready, done, timer)
	<-ready
	started := time.Now()
	churn := measurePauses(pauses, mode, heap, &stats)
	elapsed := time.Since(started)
	close(done)
	wake := <-timer
	verifyLiveHeap(heap)

	fmt.Printf("shape=%s mode=%s target_mib=%d live_bytes=%d live_objects=%d\n", args[1], mode, liveMiB, mem.HeapAlloc, mem.HeapObjects)
	for i, pause := range pauses {
		fmt.Printf("collection=%d pause_ns=%d\n", i+1, pause)
	}
	slices.Sort(pauses)
	lower := pauses[(samples-1)/2]
	median := lower + (pauses[samples/2]-lower)/2
	fmt.Printf("collections=%d median_pause_ns=%d max_pause_ns=%d churn_bytes=%d elapsed_ns=%d\n",
		samples, median, pauses[samples-1], churn, elapsed)
	fmt.Printf("timer_wakes=%d max_timer_late_ns=%d\n", wake.wakes, wake.maxLate)
}
