// Copyright 2026 The libx++ Authors. All rights reserved.
// Use of this source code is governed by a MIT license that can be
// found in the LICENSE file.

package main

import (
	"context"
	"fmt"
	"io"
	"log"
	"math"
	"net"
	"os"
	"runtime"
	"strconv"

	"example.org/xpp/bench/echo"
	"google.golang.org/grpc"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/metadata"
	"google.golang.org/grpc/status"
)

type server struct {
	echo.UnimplementedEchoServer
}

var errBadPacket = status.Error(codes.InvalidArgument, "bad packet")

func (server) Unary(ctx context.Context, in *echo.Packet) (*echo.Packet, error) {
	switch in.Seq {
	case math.MaxUint32:
		return nil, errBadPacket
	case math.MaxUint32 - 1:
		<-ctx.Done()
		return nil, ctx.Err()
	case math.MaxUint32 - 2:
		trailer := metadata.MD{}
		for _, key := range []string{"x-token", "x-token-bin"} {
			trailer.Set(key, metadata.ValueFromIncomingContext(ctx, key)...)
		}
		if err := grpc.SetTrailer(ctx, trailer); err != nil {
			return nil, err
		}
	}
	return in, nil
}

func (server) Expand(in *echo.Packet, stream grpc.ServerStreamingServer[echo.Packet]) error {
	for i := uint32(0); i < 3; i++ {
		if err := stream.Send(&echo.Packet{Data: in.Data, Seq: in.Seq + i}); err != nil {
			return err
		}
	}
	return nil
}

func (server) Collect(stream grpc.ClientStreamingServer[echo.Packet, echo.Packet]) error {
	out := new(echo.Packet)
	for {
		in, err := stream.Recv()
		if err == io.EOF {
			return stream.SendAndClose(out)
		}
		if err != nil {
			return err
		}
		out.Data = append(out.Data, in.Data...)
		out.Seq++
	}
}

func (server) Chat(stream grpc.BidiStreamingServer[echo.Packet, echo.Packet]) error {
	for {
		in, err := stream.Recv()
		if err == io.EOF {
			return nil
		}
		if err != nil {
			return err
		}
		if in.Seq == math.MaxUint32 {
			return errBadPacket
		}
		if err := stream.Send(in); err != nil {
			return err
		}
	}
}

func main() {
	if len(os.Args) != 3 {
		log.Fatalf("usage: %s PORT WORKERS", os.Args[0])
	}
	port, err := strconv.ParseUint(os.Args[1], 10, 16)
	if err != nil {
		log.Fatal(err)
	}
	workers, err := strconv.Atoi(os.Args[2])
	if err != nil || workers < 1 {
		log.Fatal("WORKERS must be a positive integer")
	}
	runtime.GOMAXPROCS(workers)
	listener, err := net.Listen("tcp4", fmt.Sprintf("127.0.0.1:%d", port))
	if err != nil {
		log.Fatal(err)
	}
	s := grpc.NewServer()
	echo.RegisterEchoServer(s, server{})
	fmt.Println("listening on", listener.Addr())
	if err := s.Serve(listener); err != nil {
		log.Fatal(err)
	}
}
