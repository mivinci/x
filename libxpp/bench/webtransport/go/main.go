// Copyright 2026 The libx++ Authors. All rights reserved.
// Use of this source code is governed by a MIT license that can be
// found in the LICENSE file.

package main

import (
	"bytes"
	"context"
	"crypto/tls"
	"errors"
	"fmt"
	"io"
	"net/http"
	"os"
	"runtime"
	"strconv"
	"sync/atomic"

	"github.com/quic-go/quic-go"
	"github.com/quic-go/quic-go/http3"
	"github.com/quic-go/quic-go/quicvarint"
	wt "github.com/quic-go/webtransport-go"
)

const origin = "https://localhost"

var usage = errors.New(`usage: wt PORT WORKERS CERT KEY [ORIGIN]
       wt --check URL CA
       wt --measure URL CA MODE STREAMS COUNT BYTES [--sessions N]
       wt --load URL CA [STREAMS COUNT BYTES]
STREAMS and COUNT are totals. Only bidi supports --sessions.`)

func main() {
	if err := run(os.Args[1:]); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}

func run(args []string) error {
	if len(args) == 3 && args[0] == "--check" {
		return client(args[1], args[2], "check", 1, 0, 0, 0)
	}
	if len(args) == 3 && args[0] == "--load" {
		return client(args[1], args[2], "load", 1, 8, 1000, 1024)
	}
	sessions := 1
	if len(args) == 9 && args[0] == "--measure" && args[7] == "--sessions" {
		if args[3] != "bidi" {
			return errors.New("only bidi supports --sessions")
		}
		sessions, _ = strconv.Atoi(args[8])
		args = args[:7]
	}
	if len(args) == 7 && args[0] == "--measure" || len(args) == 6 && args[0] == "--load" {
		mode := "load"
		if args[0] == "--measure" {
			mode = args[3]
			if mode != "bidi" && mode != "uni" && mode != "datagram" {
				return errors.New("MODE must be bidi, uni or datagram")
			}
		}
		streams, _ := strconv.Atoi(args[len(args)-3])
		count, _ := strconv.Atoi(args[len(args)-2])
		size, _ := strconv.Atoi(args[len(args)-1])
		if streams < 1 || streams > 64 || count < streams || count > 10_000_000 {
			return errors.New("need 1..64 STREAMS and STREAMS <= COUNT <= 10000000")
		}
		if sessions < 1 || streams%sessions != 0 {
			return errors.New("--sessions must be a positive divisor of STREAMS")
		}
		if streams/sessions > 32 {
			return errors.New("maximum 32 streams per session")
		}
		if sessions > 1 && count%streams != 0 {
			return errors.New("multi-session COUNT must be a multiple of STREAMS")
		}
		if (mode == "uni" || mode == "datagram") && streams != 1 {
			return errors.New("uni and datagram require STREAMS=1")
		}
		if size < 8 || size > 65536 || (mode == "datagram" || mode == "load") && size > 1150 {
			return errors.New("need 8..65536 BYTES, at most 1150 with datagrams")
		}
		return client(args[1], args[2], mode, sessions, streams, count, size)
	}
	if len(args) != 4 && len(args) != 5 {
		return usage
	}
	port, err := strconv.ParseUint(args[0], 10, 16)
	if err != nil {
		return usage
	}
	workers, err := strconv.ParseUint(args[1], 10, 16)
	if err != nil || workers < 1 {
		return usage
	}
	runtime.GOMAXPROCS(int(workers))
	allowed := origin
	if len(args) == 5 {
		allowed = args[4]
		if allowed == "" {
			return usage
		}
	}
	cert, err := tls.LoadX509KeyPair(args[2], args[3])
	if err != nil {
		return err
	}
	config := &tls.Config{
		Certificates: []tls.Certificate{cert}, NextProtos: []string{http3.NextProtoH3},
	}
	listener, err := quic.ListenAddr(fmt.Sprintf("127.0.0.1:%d", port), config,
		&quic.Config{EnableDatagrams: true})
	if err != nil {
		return err
	}
	defer listener.Close()
	fmt.Println("listening on", listener.Addr())
	for {
		conn, err := listener.Accept(context.Background())
		if err != nil {
			return err
		}
		go serve(conn, allowed)
	}
}

// v0.7.0 advertises draft02 on both ends. Its datagram API is connection-wide,
// so allow one active session per connection and check the RFC 9297 quarter ID.
func serve(conn quic.Connection, allowed string) {
	defer conn.CloseWithError(quic.ApplicationErrorCode(http3.ErrCodeNoError), "")
	var active atomic.Bool
	var server wt.Server
	server.CheckOrigin = func(r *http.Request) bool {
		values := r.Header.Values("Origin")
		return len(values) == 1 && values[0] == allowed
	}
	server.H3.Handler = http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.RequestURI() != "/echo" {
			http.NotFound(w, r)
			return
		}
		if r.URL.Scheme != "https" || !conn.ConnectionState().SupportsDatagrams {
			w.WriteHeader(http.StatusBadRequest)
			return
		}
		if !active.CompareAndSwap(false, true) {
			w.WriteHeader(http.StatusServiceUnavailable)
			return
		}
		defer active.Store(false)
		s, err := server.Upgrade(w, r)
		if err != nil {
			status := http.StatusBadRequest
			if !server.CheckOrigin(r) {
				status = http.StatusForbidden
			}
			http.Error(w, err.Error(), status)
			return
		}
		// Upgrade hijacks CONNECT. Finish our half when the peer closes the session.
		control := r.Body.(http3.HTTPStreamer).HTTPStream()
		defer control.Close()
		go acceptBidi(s)
		go acceptUni(s)
		echoDatagrams(s.Context(), conn, uint64(control.StreamID())/4)
	})
	server.ServeQUICConn(conn)
}

func echoDatagrams(ctx context.Context, conn quic.Connection, quarter uint64) {
	for ctx.Err() == nil {
		data, err := conn.ReceiveDatagram(ctx)
		if err != nil {
			return
		}
		id, err := quicvarint.Read(bytes.NewReader(data))
		if err != nil || id >= 1<<60 {
			conn.CloseWithError(quic.ApplicationErrorCode(http3.ErrCodeDatagramError), "")
			return
		}
		if id != quarter {
			continue
		}
		// The original packet includes the correct quarter ID for the reply.
		err = conn.SendDatagram(data)
		if err != nil && !errors.Is(err, &quic.DatagramTooLargeError{}) {
			return
		}
	}
}

func acceptBidi(s *wt.Session) {
	for {
		stream, err := s.AcceptStream(s.Context())
		if err != nil {
			return
		}
		go echo(stream, stream)
	}
}

func acceptUni(s *wt.Session) {
	for {
		in, err := s.AcceptUniStream(s.Context())
		if err != nil {
			return
		}
		out, err := s.OpenUniStreamSync(s.Context())
		if err != nil {
			in.CancelRead(1)
			return
		}
		go echo(in, out)
	}
}

func echo(in wt.ReceiveStream, out wt.SendStream) {
	if _, err := io.Copy(out, in); err != nil {
		in.CancelRead(1)
		out.CancelWrite(1)
		return
	}
	out.Close()
}
