// Copyright 2026 The libx++ Authors. All rights reserved.
// Use of this source code is governed by a MIT license that can be
// found in the LICENSE file.

package main

import (
	"context"
	"fmt"
	"io"
	"math"
	"slices"
	"time"

	"example.org/xpp/bench/echo"
	"google.golang.org/grpc"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/metadata"
	"google.golang.org/grpc/status"
)

func expectBadPacket(err error) error {
	s := status.Convert(err)
	if s.Code() != codes.InvalidArgument || s.Message() != "bad packet" {
		return fmt.Errorf("expected InvalidArgument 'bad packet', got %v", err)
	}
	return nil
}

func checkTrailers(ctx context.Context, client echo.EchoClient) error {
	var headers metadata.MD
	_, err := client.Unary(ctx, &echo.Packet{Seq: math.MaxUint32}, grpc.Header(&headers))
	if err := expectBadPacket(err); err != nil {
		return err
	}
	if len(headers) != 0 {
		return fmt.Errorf("expected trailers-only error, got initial headers %v", headers)
	}

	tokens := metadata.Pairs("x-token", "echo-check", "x-token-bin", "\x00\xff\x80\x01")
	ctx = metadata.NewOutgoingContext(ctx, tokens)
	in := &echo.Packet{Seq: math.MaxUint32 - 2, Data: []byte{0xff, 0}}
	var trailer metadata.MD
	got, err := client.Unary(ctx, in, grpc.Trailer(&trailer))
	if err := verify(in, got, err); err != nil {
		return err
	}
	for key, want := range tokens {
		if values := trailer.Get(key); !slices.Equal(values, want) {
			return fmt.Errorf("trailer %s = %q, want %q", key, values, want)
		}
	}
	return nil
}

func checkExpand(ctx context.Context, client echo.EchoClient) error {
	in := &echo.Packet{Seq: math.MaxUint32 - 1, Data: []byte{0, 0xff, 3}}
	stream, err := client.Expand(ctx, in)
	if err != nil {
		return err
	}
	for _, seq := range []uint32{math.MaxUint32 - 1, math.MaxUint32, 0} {
		got, err := stream.Recv()
		if err := verify(&echo.Packet{Data: in.Data, Seq: seq}, got, err); err != nil {
			return err
		}
	}
	if _, err := stream.Recv(); err != io.EOF {
		return fmt.Errorf("expected EOF after three replies, got %v", err)
	}
	return nil
}

func checkCollect(ctx context.Context, client echo.EchoClient, packets []*echo.Packet) error {
	stream, err := client.Collect(ctx)
	if err != nil {
		return err
	}
	want := &echo.Packet{Seq: uint32(len(packets))}
	for _, in := range packets {
		if err := stream.Send(in); err != nil {
			return err
		}
		want.Data = append(want.Data, in.Data...)
	}
	got, err := stream.CloseAndRecv()
	return verify(want, got, err)
}

func checkChat(ctx context.Context, client echo.EchoClient, batch []*echo.Packet, fail bool) error {
	stream, err := client.Chat(ctx)
	if err != nil {
		return err
	}
	for _, in := range batch {
		if err := stream.Send(in); err != nil {
			return err
		}
		// Require each echo before sending the next message or half-closing.
		got, err := stream.Recv()
		if err := verify(in, got, err); err != nil {
			return err
		}
	}
	if fail {
		if err := stream.Send(&echo.Packet{Seq: math.MaxUint32}); err != nil {
			return err
		}
		_, err := stream.Recv()
		return expectBadPacket(err)
	}
	if err := stream.CloseSend(); err != nil {
		return err
	}
	if _, err := stream.Recv(); err != io.EOF {
		return fmt.Errorf("expected EOF after half-close, got %v", err)
	}
	return nil
}

func checkCancellation(ctx context.Context, conn *grpc.ClientConn, client echo.EchoClient, tonic bool) error {
	wait := &echo.Packet{Seq: math.MaxUint32 - 1}
	deadline, stop := context.WithTimeout(ctx, 100*time.Millisecond)
	_, err := client.Unary(deadline, wait)
	stop()
	// Tonic's server timer can win the race with the local deadline.
	// Its TimeoutExpired maps to this specific status and message.
	peerTimeout := tonic && status.Code(err) == codes.Canceled && status.Convert(err).Message() == "Timeout expired"
	if status.Code(err) != codes.DeadlineExceeded && !peerTimeout {
		return fmt.Errorf("expected DeadlineExceeded, got %v", err)
	}
	if err := unary(ctx, client, &echo.Packet{Seq: 7}); err != nil {
		return fmt.Errorf("after deadline: %w", err)
	}

	// Split Unary at the send/receive boundary. A second round trip on the
	// same transport ensures the pending request has gone out before cancel.
	pending, cancel := context.WithCancel(ctx)
	defer cancel()
	stream, err := conn.NewStream(pending, &grpc.StreamDesc{}, echo.Echo_Unary_FullMethodName)
	if err != nil {
		return err
	}
	if err := stream.SendMsg(wait); err != nil {
		return err
	}
	if err := unary(ctx, client, &echo.Packet{Seq: 8}); err != nil {
		return fmt.Errorf("during pending unary: %w", err)
	}
	cancel()
	if err := stream.RecvMsg(new(echo.Packet)); status.Code(err) != codes.Canceled {
		return fmt.Errorf("expected Canceled, got %v", err)
	}
	if err := unary(ctx, client, &echo.Packet{Seq: 9}); err != nil {
		return fmt.Errorf("after cancel: %w", err)
	}
	return nil
}

func check(conn *grpc.ClientConn, tonic bool) error {
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	client := echo.NewEchoClient(conn)
	packets := []*echo.Packet{
		{Seq: 42, Data: []byte{1, 0, 0xff}},
		{},
		{Seq: 17, Data: []byte{0x80, 7}},
	}
	if err := unary(ctx, client, packets[0]); err != nil {
		return fmt.Errorf("Unary: %w", err)
	}
	if err := checkTrailers(ctx, client); err != nil {
		return fmt.Errorf("Unary trailers: %w", err)
	}
	if err := checkExpand(ctx, client); err != nil {
		return fmt.Errorf("Expand: %w", err)
	}
	if err := checkCollect(ctx, client, nil); err != nil {
		return fmt.Errorf("empty Collect: %w", err)
	}
	if err := checkCollect(ctx, client, packets); err != nil {
		return fmt.Errorf("Collect: %w", err)
	}
	for _, fail := range []bool{false, true} {
		if err := checkChat(ctx, client, packets, fail); err != nil {
			return fmt.Errorf("Chat (error after data = %t): %w", fail, err)
		}
	}
	return checkCancellation(ctx, conn, client, tonic)
}
