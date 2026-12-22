package main

import (
	"flag"
	"fmt"
	"log"
	"net"
	"net/http"

	"github.com/coder/websocket"
)

func main() {
	compress := flag.Bool("compress", false, "enable permessage-deflate")
	flag.Parse()

	mode := websocket.CompressionDisabled
	if *compress {
		mode = websocket.CompressionContextTakeover
	}
	opts := &websocket.AcceptOptions{
		InsecureSkipVerify: true,
		CompressionMode:    mode,
	}
	server := &http.Server{
		Handler: http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			conn, err := websocket.Accept(w, r, opts)
			if err != nil {
				return
			}
			defer conn.CloseNow()
			conn.SetReadLimit(32 << 20)
			ctx := r.Context()
			for {
				typ, data, err := conn.Read(ctx)
				if err != nil {
					return
				}
				if err := conn.Write(ctx, typ, data); err != nil {
					return
				}
			}
		}),
	}
	ln, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		log.Fatal(err)
	}
	fmt.Println(ln.Addr())
	log.Fatal(server.Serve(ln))
}
