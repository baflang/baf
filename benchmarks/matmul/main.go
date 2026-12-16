package main

import "fmt"

const matrixSize = 640

func fillMatrices(a, b []float64, n int) {
	for i := 0; i < n; i++ {
		row := i * n
		for j := 0; j < n; j++ {
			a[row+j] = float64((i*31+j*17)%97) / 97.0
			b[row+j] = float64((i*13+j*29)%89) / 89.0
		}
	}
}

func multiply(a, b, c []float64, n int) {
	for i := 0; i < n; i++ {
		rowA := i * n
		rowC := rowA
		for k := 0; k < n; k++ {
			aik := a[rowA+k]
			rowB := k * n
			for j := 0; j < n; j++ {
				c[rowC+j] += aik * b[rowB+j]
			}
		}
	}
}

func main() {
	n := matrixSize
	total := n * n
	a := make([]float64, total)
	b := make([]float64, total)
	c := make([]float64, total)

	fillMatrices(a, b, n)
	multiply(a, b, c, n)

	checksum := 0.0
	for i := 0; i < n; i++ {
		checksum += c[i*n+i]
	}
	checksum += c[total-1]
	fmt.Printf("%.4f\n", checksum)
}
