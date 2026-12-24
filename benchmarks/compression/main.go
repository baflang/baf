package main

import (
	"bytes"
	"compress/flate"
	"compress/gzip"
	"compress/zlib"
	"fmt"
	"hash/fnv"
	"io"
	"os"
	"strconv"
	"time"

	"github.com/klauspost/compress/zstd"
)

const deflateLevel = 6
const zstdLevel = 3

// What the encoders of all formats have in common.
type encoder interface {
	io.WriteCloser
	Reset(io.Writer)
}

func check[T any](value T, err error) T {
	if err != nil {
		panic(err)
	}
	return value
}

func newEncoder(format string) encoder {
	switch format {
	case "deflate":
		return check(flate.NewWriter(nil, deflateLevel))
	case "gzip":
		return check(gzip.NewWriterLevel(nil, deflateLevel))
	case "zlib":
		return check(zlib.NewWriterLevel(nil, deflateLevel))
	case "zstd":
		return check(zstd.NewWriter(nil,
			zstd.WithEncoderLevel(zstd.EncoderLevelFromZstd(zstdLevel)), zstd.WithEncoderConcurrency(1)))
	}
	panic("unknown format")
}

// Returns a function that starts decoding a stream, with the same decoder each
// time.
func newDecoder(format string) func(io.Reader) io.Reader {
	switch format {
	case "deflate":
		r := flate.NewReader(nil)
		return func(input io.Reader) io.Reader {
			check(0, r.(flate.Resetter).Reset(input, nil))
			return r
		}
	case "gzip":
		r := new(gzip.Reader)
		return func(input io.Reader) io.Reader {
			check(0, r.Reset(input))
			return r
		}
	case "zlib":
		var r io.ReadCloser
		return func(input io.Reader) io.Reader {
			if r == nil {
				r = check(zlib.NewReader(input))
			} else {
				check(0, r.(zlib.Resetter).Reset(input, nil))
			}
			return r
		}
	case "zstd":
		r := check(zstd.NewReader(nil, zstd.WithDecoderConcurrency(1)))
		return func(input io.Reader) io.Reader {
			check(0, r.Reset(input))
			return r
		}
	}
	panic("unknown format")
}

// Decodes data into out, which has room for one byte more than the payload.
func decode(start func(io.Reader) io.Reader, data, out []byte) int {
	r := start(bytes.NewReader(data))
	total := 0
	for {
		n, err := r.Read(out[total:])
		total += n
		if err == io.EOF {
			return total
		}
		if err != nil {
			panic(err)
		}
	}
}

func main() {
	if len(os.Args) != 5 {
		panic("usage: compression deflate|gzip|zlib|zstd compress|decompress passes fixtures")
	}
	format := os.Args[1]
	passes := check(strconv.Atoi(os.Args[3]))
	fixture := check(os.ReadFile(os.Args[4] + "/payload." + format))
	start := newDecoder(format)
	out := make([]byte, 1<<20)
	payload := bytes.Clone(out[:decode(start, fixture, out)])

	samples := make([]int64, passes)
	size := len(fixture)
	var elapsed int64
	if os.Args[2] == "compress" {
		w := newEncoder(format)
		packed := bytes.NewBuffer(make([]byte, 0, 1<<20))
		started := time.Now()
		for i := range samples {
			sampleStarted := time.Now()
			packed.Reset()
			w.Reset(packed)
			check(w.Write(payload))
			check(0, w.Close())
			samples[i] = time.Since(sampleStarted).Nanoseconds()
		}
		elapsed = time.Since(started).Nanoseconds()
		size = packed.Len()
		fixture = packed.Bytes()
	} else {
		started := time.Now()
		for i := range samples {
			sampleStarted := time.Now()
			n := decode(start, fixture, out)
			samples[i] = time.Since(sampleStarted).Nanoseconds()
			if n != len(payload) {
				panic("decompressed data has the wrong size")
			}
		}
		elapsed = time.Since(started).Nanoseconds()
	}

	if !bytes.Equal(out[:decode(start, fixture, out)], payload) {
		panic("round trip did not return the payload")
	}
	hash := fnv.New64a()
	_, _ = hash.Write(payload)
	fmt.Println(hash.Sum64()&0x7fffffffffffffff, passes*len(payload), elapsed, size)
	for _, sample := range samples {
		fmt.Println(sample)
	}
}
