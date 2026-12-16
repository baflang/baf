package main

import "fmt"

func nextRand(state *uint64) uint64 {
	x := *state
	x ^= x << 13
	x ^= x >> 7
	x ^= x << 17
	*state = x
	return x
}

func main() {
	const (
		rounds    = 4
		ops       = 200000
		keySpace  = 100000
		deleteOps = 60000
	)

	var rng uint64 = 88172645463325252
	var totalRemaining int64
	var totalHits int64
	var lookupSum int64
	var remainingSum int64

	for r := 0; r < rounds; r++ {
		m := make(map[int64]int64)
		keys := make([]int64, 0, ops)

		for i := 0; i < ops; i++ {
			k := int64(nextRand(&rng) % uint64(keySpace))
			keys = append(keys, k)
			m[k]++
		}

		for i := 0; i < ops; i++ {
			k := int64(nextRand(&rng) % uint64(keySpace))
			if v, ok := m[k]; ok {
				totalHits++
				lookupSum += v
			}
		}

		for i := 0; i < deleteOps; i++ {
			delete(m, keys[i])
		}

		for k, v := range m {
			remainingSum += k*3 + v
		}
		totalRemaining += int64(len(m))
	}

	fmt.Printf("%d %d %d %d\n", totalRemaining, totalHits, lookupSum, remainingSum)
}
