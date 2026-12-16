package main

import "fmt"

type Node struct {
	left  *Node
	right *Node
}

func makeTree(depth int) *Node {
	if depth > 0 {
		return &Node{
			left:  makeTree(depth - 1),
			right: makeTree(depth - 1),
		}
	}
	return &Node{}
}

func checkTree(n *Node) int {
	if n.left == nil {
		return 1
	}
	return 1 + checkTree(n.left) + checkTree(n.right)
}

func main() {
	const minDepth = 4
	const maxDepth = 15
	stretchDepth := maxDepth + 1

	stretchTree := makeTree(stretchDepth)
	fmt.Printf("stretch tree of depth %d\t check: %d\n", stretchDepth, checkTree(stretchTree))
	stretchTree = nil

	longLived := makeTree(maxDepth)

	for depth := minDepth; depth <= maxDepth; depth += 2 {
		iterations := 1 << (maxDepth - depth + minDepth)
		check := 0
		for i := 0; i < iterations; i++ {
			t := makeTree(depth)
			check += checkTree(t)
		}
		fmt.Printf("%d\t trees of depth %d\t check: %d\n", iterations, depth, check)
	}

	fmt.Printf("long lived tree of depth %d\t check: %d\n", maxDepth, checkTree(longLived))
}
