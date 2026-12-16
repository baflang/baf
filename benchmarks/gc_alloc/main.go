package main

import (
	"fmt"
	"os"
	"runtime"
	"strconv"
	"sync"
	"time"
)

const (
	batches         = 256
	liveChains      = 16384
	chainLength     = 8
	chainsPerBatch  = 512
	buffersPerBatch = 32
	bufferStride    = 4096
)

type node struct {
	value int64
	next  *node
}

func makeChain(seed int) *node {
	var head *node
	for i := range chainLength {
		head = &node{value: int64(seed + i), next: head}
	}
	return head
}

func sumChains(chains []*node) int64 {
	var sum int64
	for _, head := range chains {
		for node := head; node != nil; node = node.next {
			sum += node.value
		}
	}
	return sum
}

func allocateBatch(batch int) int64 {
	chains := make([]*node, chainsPerBatch)
	for i := range chains {
		chains[i] = makeChain(batch*chainsPerBatch + i)
	}

	buffers := make([][]byte, buffersPerBatch)
	for i := range buffers {
		size := 16384 + (i%2)*49152
		buffer := make([]byte, size)
		for offset := 0; offset < size; offset += bufferStride {
			buffer[offset] = byte((batch + i + offset/bufferStride) % 251)
		}
		buffers[i] = buffer
	}

	sum := sumChains(chains)
	for _, buffer := range buffers {
		for offset := 0; offset < len(buffer); offset += bufferStride {
			sum += int64(buffer[offset])
		}
	}
	return sum
}

func main() {
	if len(os.Args) != 2 {
		panic("usage: gc_alloc workers")
	}
	workers, err := strconv.Atoi(os.Args[1])
	if err != nil || workers < 1 || workers > batches {
		panic("workers must be between 1 and 256")
	}
	runtime.GOMAXPROCS(workers)

	samples := make([]int64, batches)
	results := make([]int64, workers)
	var ready, done sync.WaitGroup
	start := make(chan struct{})
	ready.Add(workers)
	done.Add(workers)
	for workerID := range workers {
		go func() {
			firstLive, lastLive := liveChains*workerID/workers, liveChains*(workerID+1)/workers
			roots := make([]*node, lastLive-firstLive)
			for i := range roots {
				roots[i] = makeChain(firstLive + i)
			}
			ready.Done()
			<-start

			var sum int64
			firstBatch, lastBatch := batches*workerID/workers, batches*(workerID+1)/workers
			for batch := firstBatch; batch < lastBatch; batch++ {
				started := time.Now()
				sum += allocateBatch(batch)
				samples[batch] = time.Since(started).Nanoseconds()
			}
			results[workerID] = sum + sumChains(roots)
			done.Done()
		}()
	}
	ready.Wait()
	started := time.Now()
	close(start)
	done.Wait()
	elapsed := time.Since(started).Nanoseconds()

	var checksum int64
	for _, result := range results {
		checksum += result
	}
	fmt.Println(checksum, batches, elapsed)
	for _, sample := range samples {
		fmt.Println(sample)
	}
}
