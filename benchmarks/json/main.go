package main

import (
	"bytes"
	json "encoding/json/v2"
	"fmt"
	"hash/fnv"
	"os"
	"strconv"
	"strings"
	"time"
)

type Payload struct {
	Small  Record1  `json:"small"`
	Medium Record8  `json:"medium"`
	Wide   Record64 `json:"wide"`
}

type Item struct {
	ID   int32  `json:"id"`
	Name string `json:"name"`
}

func buildPayload() []byte {
	var data strings.Builder
	data.WriteString(`{"small":`)
	writeRecord(&data, 1)
	data.WriteString(`,"medium":`)
	writeRecord(&data, 8)
	data.WriteString(`,"wide":`)
	writeRecord(&data, 64)
	data.WriteByte('}')
	return []byte(data.String())
}

func writeRecord(data *strings.Builder, width int) {
	values := []string{
		`"Baf \"JSON\"\\codec"`, `1.25`, `-123.125`,
		`-127`, `18446744073709551615`, `true`,
		`{"id":7,"name":"nested"}`,
		`[{"id":8,"name":"first"},{"id":9,"name":"second"}]`,
		`-32767`, `-2147483647`, `-9223372036854775807`, `255`, `65535`, `4294967295`,
		`[1,-2,3]`, `["red","green","blue"]`,
	}
	data.WriteByte('{')
	for i := range width {
		if i > 0 {
			data.WriteByte(',')
		}
		data.WriteString(`"f` + strconv.Itoa(1000+i) + `":` + values[i%len(values)])
	}
	data.WriteByte('}')
}

func encodePayload(payload *Payload) []byte {
	data, err := json.Marshal(payload)
	if err != nil {
		panic(err)
	}
	return data
}

func decodePayload(data []byte) Payload {
	var payload Payload
	if err := json.Unmarshal(data, &payload); err != nil {
		panic(err)
	}
	return payload
}

func checksum(data []byte) uint64 {
	hash := fnv.New64a()
	_, _ = hash.Write(data)
	return hash.Sum64() & 0x7fffffffffffffff
}

func main() {
	args := os.Args
	if len(args) != 2 {
		panic("usage: json round-trips")
	}
	count, err := strconv.Atoi(args[1])
	if err != nil || count < 1 || count > 1_000_000 {
		panic("round trips must be between 1 and 1000000")
	}

	data := buildPayload()
	payload := decodePayload(data)
	samples := make([]int64, count)
	started := time.Now()
	for i := range samples {
		roundTripStarted := time.Now()
		payload = decodePayload(encodePayload(&payload))
		samples[i] = time.Since(roundTripStarted).Nanoseconds()
	}
	elapsed := time.Since(started).Nanoseconds()

	encoded := encodePayload(&payload)
	if !bytes.Equal(encoded, data) {
		panic("round-trip payload did not match the fixture")
	}
	fmt.Println(checksum(encoded), count, elapsed)
	for _, sample := range samples {
		fmt.Println(sample)
	}
}

type Record1 struct {
	F1000 string `json:"f1000"`
}

type Record8 struct {
	F1000 string  `json:"f1000"`
	F1001 float32 `json:"f1001"`
	F1002 float64 `json:"f1002"`
	F1003 int8    `json:"f1003"`
	F1004 uint64  `json:"f1004"`
	F1005 bool    `json:"f1005"`
	F1006 Item    `json:"f1006"`
	F1007 []Item  `json:"f1007"`
}

type Record64 struct {
	F1000 string   `json:"f1000"`
	F1001 float32  `json:"f1001"`
	F1002 float64  `json:"f1002"`
	F1003 int8     `json:"f1003"`
	F1004 uint64   `json:"f1004"`
	F1005 bool     `json:"f1005"`
	F1006 Item     `json:"f1006"`
	F1007 []Item   `json:"f1007"`
	F1008 int16    `json:"f1008"`
	F1009 int32    `json:"f1009"`
	F1010 int64    `json:"f1010"`
	F1011 uint8    `json:"f1011"`
	F1012 uint16   `json:"f1012"`
	F1013 uint32   `json:"f1013"`
	F1014 []int32  `json:"f1014"`
	F1015 []string `json:"f1015"`
	F1016 string   `json:"f1016"`
	F1017 float32  `json:"f1017"`
	F1018 float64  `json:"f1018"`
	F1019 int8     `json:"f1019"`
	F1020 uint64   `json:"f1020"`
	F1021 bool     `json:"f1021"`
	F1022 Item     `json:"f1022"`
	F1023 []Item   `json:"f1023"`
	F1024 int16    `json:"f1024"`
	F1025 int32    `json:"f1025"`
	F1026 int64    `json:"f1026"`
	F1027 uint8    `json:"f1027"`
	F1028 uint16   `json:"f1028"`
	F1029 uint32   `json:"f1029"`
	F1030 []int32  `json:"f1030"`
	F1031 []string `json:"f1031"`
	F1032 string   `json:"f1032"`
	F1033 float32  `json:"f1033"`
	F1034 float64  `json:"f1034"`
	F1035 int8     `json:"f1035"`
	F1036 uint64   `json:"f1036"`
	F1037 bool     `json:"f1037"`
	F1038 Item     `json:"f1038"`
	F1039 []Item   `json:"f1039"`
	F1040 int16    `json:"f1040"`
	F1041 int32    `json:"f1041"`
	F1042 int64    `json:"f1042"`
	F1043 uint8    `json:"f1043"`
	F1044 uint16   `json:"f1044"`
	F1045 uint32   `json:"f1045"`
	F1046 []int32  `json:"f1046"`
	F1047 []string `json:"f1047"`
	F1048 string   `json:"f1048"`
	F1049 float32  `json:"f1049"`
	F1050 float64  `json:"f1050"`
	F1051 int8     `json:"f1051"`
	F1052 uint64   `json:"f1052"`
	F1053 bool     `json:"f1053"`
	F1054 Item     `json:"f1054"`
	F1055 []Item   `json:"f1055"`
	F1056 int16    `json:"f1056"`
	F1057 int32    `json:"f1057"`
	F1058 int64    `json:"f1058"`
	F1059 uint8    `json:"f1059"`
	F1060 uint16   `json:"f1060"`
	F1061 uint32   `json:"f1061"`
	F1062 []int32  `json:"f1062"`
	F1063 []string `json:"f1063"`
}
