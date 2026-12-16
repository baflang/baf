package main

import (
	"cmp"
	"fmt"
	"os"
	"slices"
	"strconv"
	"time"
)

const (
	seed       uint64 = 0x243f6a8885a308d3
	hashOffset uint64 = 0xcbf29ce484222325
	hashPrime  uint64 = 0x100000001b3
)

type record struct {
	key   uint64
	id    uint64
	guard uint64
}

func nextValue(state uint64) uint64 {
	state ^= state << 13
	state ^= state >> 7
	return state ^ (state << 17)
}

func fillKeys(keys []uint64, pattern string, state uint64) {
	for i := range keys {
		switch pattern {
		case "sorted", "nearly_sorted":
			keys[i] = uint64(i)
		case "reverse":
			keys[i] = uint64(len(keys) - 1 - i)
		default:
			state = nextValue(state)
			keys[i] = state
			if pattern == "few_unique" {
				keys[i] = state & 7
			}
		}
	}
	if pattern == "nearly_sorted" {
		for i := 1; i <= 4; i++ {
			at := i * len(keys) / 5
			keys[at], keys[at+1] = keys[at+1], keys[at]
		}
	}
}

func benchKeys(size int, pattern string, samples []int64) uint64 {
	keys := make([]uint64, size)
	checksum := hashOffset
	for i := range samples {
		fillKeys(keys, pattern, seed+uint64(i))
		started := time.Now()
		slices.SortFunc(keys, cmp.Compare[uint64])
		samples[i] = time.Since(started).Nanoseconds()
		for j, key := range keys {
			if j > 0 && keys[j-1] > key {
				panic("unordered keys")
			}
			checksum = (checksum ^ key) * hashPrime
		}
	}
	return checksum
}

func benchRecords(size int, samples []int64) uint64 {
	records := make([]record, size)
	checksum := hashOffset
	for i := range samples {
		state := seed + uint64(i)
		for j := range records {
			state = nextValue(state)
			id := uint64(j)
			records[j] = record{key: state, id: id, guard: state ^ id}
		}
		started := time.Now()
		slices.SortFunc(records, func(a, b record) int { return cmp.Compare(a.key, b.key) })
		samples[i] = time.Since(started).Nanoseconds()
		for j, record := range records {
			if (j > 0 && records[j-1].key >= record.key) || record.guard != (record.key^record.id) {
				panic("unordered keys or corrupt record")
			}
			checksum = ((checksum^record.key)*hashPrime ^ record.id) * hashPrime
		}
	}
	return checksum
}

func main() {
	if len(os.Args) != 4 {
		panic("usage: sort random|sorted|reverse|nearly_sorted|few_unique|records size samples")
	}
	pattern := os.Args[1]
	size, sizeErr := strconv.Atoi(os.Args[2])
	count, countErr := strconv.Atoi(os.Args[3])
	if sizeErr != nil || countErr != nil || size < 8 || count < 1 {
		panic("invalid size or sample count")
	}
	samples := make([]int64, count)
	var checksum uint64
	switch pattern {
	case "records":
		checksum = benchRecords(size, samples)
	case "random", "sorted", "reverse", "nearly_sorted", "few_unique":
		checksum = benchKeys(size, pattern, samples)
	default:
		panic("invalid sort pattern")
	}
	var elapsed int64
	for _, sample := range samples {
		elapsed += sample
	}
	fmt.Printf("%d %d %d\n", checksum, size*count, elapsed)
	for _, sample := range samples {
		fmt.Println(sample)
	}
}
