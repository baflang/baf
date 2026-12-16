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
	spawnBatchCount = 128
	tasksPerBatch   = 1024
	mutexWorkers    = 4
	mutexBatchCount = 512
	locksPerBatch   = 512
)

func spawnBatches(samples []int64) int64 {
	results := make([]int64, tasksPerBatch)
	var done sync.WaitGroup
	var checksum int64
	for batch := range spawnBatchCount {
		started := time.Now()
		done.Add(tasksPerBatch)
		for i := range tasksPerBatch {
			go func() {
				results[i] = int64((batch*tasksPerBatch + i) % 97)
				done.Done()
			}()
		}
		done.Wait()
		for _, value := range results {
			checksum += value
		}
		samples[batch] = time.Since(started).Nanoseconds()
	}
	return checksum
}

func mutexBatches(samples []int64) int64 {
	var counter int64
	var lock sync.Mutex
	var ready, done sync.WaitGroup
	start := make(chan struct{})
	ready.Add(mutexWorkers)
	done.Add(mutexWorkers)
	for worker := range mutexWorkers {
		go func() {
			delta := int64(worker + 1)
			ready.Done()
			<-start
			for batch := range mutexBatchCount {
				started := time.Now()
				for range locksPerBatch {
					lock.Lock()
					counter += delta
					lock.Unlock()
				}
				samples[worker*mutexBatchCount+batch] = time.Since(started).Nanoseconds()
			}
			done.Done()
		}()
	}
	ready.Wait()
	close(start)
	done.Wait()
	return counter
}

func main() {
	if len(os.Args) != 3 || (os.Args[1] != "spawn" && os.Args[1] != "mutex") {
		panic("usage: task_runtime spawn|mutex cpus")
	}
	cpus, err := strconv.Atoi(os.Args[2])
	if err != nil || cpus < 1 {
		panic("cpus must be a positive integer")
	}
	runtime.GOMAXPROCS(cpus)

	sampleCount, work := spawnBatchCount, spawnBatchCount*tasksPerBatch
	measure := spawnBatches
	if os.Args[1] == "mutex" {
		sampleCount = mutexWorkers * mutexBatchCount
		work = sampleCount * locksPerBatch
		measure = mutexBatches
	}
	samples := make([]int64, sampleCount)
	started := time.Now()
	checksum := measure(samples)
	elapsed := time.Since(started).Nanoseconds()

	fmt.Println(checksum, work, elapsed)
	for _, sample := range samples {
		fmt.Println(sample)
	}
}
