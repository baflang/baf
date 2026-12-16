package main

import (
	"fmt"
	"os"
	"strconv"
	"time"
)

const liveKeys int64 = 40_000
const batchSize int64 = 128

func main() {
	args := os.Args
	if len(args) != 3 || (args[1] != "reuse" && args[1] != "rotate") {
		panic("usage: hashmap_churn reuse|rotate batches")
	}
	batches, err := strconv.ParseInt(args[2], 10, 64)
	if err != nil || batches < 1 || batches > 1_000_000 {
		panic("batches must be between 1 and 1000000")
	}
	rotate := args[1] == "rotate"

	table := make(map[int64]int64, liveKeys)
	for key := range liveKeys {
		table[key] = key
	}

	samples := make([]int64, batches)
	var checksum int64
	started := time.Now()
	for batch := range batches {
		batchStarted := time.Now()
		for offset := range batchSize {
			i := batch*batchSize + offset
			oldKey := i % liveKeys
			newKey := oldKey
			if rotate {
				oldKey, newKey = i, i+liveKeys
			}
			delete(table, oldKey)
			table[newKey] = i
			checksum += table[newKey]
		}
		samples[batch] = time.Since(batchStarted).Nanoseconds()
	}
	elapsed := time.Since(started).Nanoseconds()
	work := batches * batchSize
	if int64(len(table)) != liveKeys || checksum != work*(work-1)/2 {
		panic("unexpected map size or checksum")
	}
	fmt.Println(checksum, work, elapsed)
	for _, sample := range samples {
		fmt.Println(sample)
	}
}
