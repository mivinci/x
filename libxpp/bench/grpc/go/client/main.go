// Copyright 2026 The libx++ Authors. All rights reserved.
// Use of this source code is governed by a MIT license that can be
// found in the LICENSE file.

package main

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"math"
	"net"
	"os"
	"strconv"
	"sync/atomic"

	"example.org/xpp/bench/echo"
	"google.golang.org/grpc"
	"google.golang.org/grpc/credentials/insecure"
)

func verify(want, got *echo.Packet, err error) error {
	if err != nil {
		return err
	}
	if got.Seq != want.Seq {
		return fmt.Errorf("got seq %d, want %d", got.Seq, want.Seq)
	}
	if !bytes.Equal(got.Data, want.Data) {
		return fmt.Errorf("data mismatch at seq %d (received %d bytes, expected %d)",
			want.Seq, len(got.Data), len(want.Data))
	}
	return nil
}

func unary(ctx context.Context, client echo.EchoClient, in *echo.Packet) error {
	got, err := client.Unary(ctx, in)
	return verify(in, got, err)
}

func run(args []string) error {
	usage := errors.New("usage: client check HOST:PORT [--tonic]\n" +
		"       client load HOST:PORT CONNECTIONS STREAMS COUNT BYTES")
	connections, streams, count, size := 1, 0, 0, 0
	switch {
	case (len(args) == 2 || len(args) == 3 && args[2] == "--tonic") && args[0] == "check":
	case len(args) == 6 && args[0] == "load":
		for i, dst := range []*int{&connections, &streams, &count, &size} {
			value, err := strconv.Atoi(args[i+2])
			if err != nil {
				return usage
			}
			*dst = value
		}
		if connections < 1 || streams < 1 || count/streams < connections || size < 0 {
			return errors.New("need positive CONNECTIONS and STREAMS, " +
				"COUNT >= CONNECTIONS * STREAMS and BYTES >= 0")
		}
		if uint64(count) >= math.MaxUint32-2 {
			return errors.New("COUNT reaches sequence numbers reserved for the interop checks")
		}
	default:
		return usage
	}

	// A ClientConn can reconnect. Count physical connections, including warmup.
	var opened atomic.Int64
	var dialer net.Dialer
	dial := func(ctx context.Context, address string) (net.Conn, error) {
		conn, err := dialer.DialContext(ctx, "tcp", address)
		if err == nil {
			opened.Add(1)
		}
		return conn, err
	}
	conns := make([]*grpc.ClientConn, connections)
	for i := range conns {
		conn, err := grpc.NewClient("passthrough:///"+args[1],
			grpc.WithTransportCredentials(insecure.NewCredentials()), grpc.WithContextDialer(dial))
		if err != nil {
			return err
		}
		defer conn.Close()
		conns[i] = conn
	}
	if args[0] == "check" {
		if err := check(conns[0], len(args) == 3); err != nil {
			return err
		}
	} else {
		result, err := load(conns, streams, count, size)
		if err != nil {
			return err
		}
		result.Connections = opened.Load()
		if err := json.NewEncoder(os.Stdout).Encode(result); err != nil {
			return err
		}
		if result.Errors != 0 {
			return fmt.Errorf("%d failed requests", result.Errors)
		}
	}
	if got := opened.Load(); got != int64(connections) {
		return fmt.Errorf("opened %d TCP connections, want %d", got, connections)
	}
	return nil
}

func main() {
	if err := run(os.Args[1:]); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
