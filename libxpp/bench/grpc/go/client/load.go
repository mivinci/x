// Copyright 2026 The libx++ Authors. All rights reserved.
// Use of this source code is governed by a MIT license that can be
// found in the LICENSE file.

package main

import (
	"context"
	"fmt"
	"math"
	"os"
	"slices"
	"sync"
	"sync/atomic"
	"time"

	"example.org/xpp/bench/echo"
	"google.golang.org/grpc"
)

type result struct {
	Count       int     `json:"count"`
	Errors      int64   `json:"errors"`
	Connections int64   `json:"connections"`
	Elapsed     float64 `json:"elapsed"`
	RPS         float64 `json:"rps"`
	P50         float64 `json:"p50_us"`
	P95         float64 `json:"p95_us"`
	P99         float64 `json:"p99_us"`
	P999        float64 `json:"p999_us"`
}

func load(conns []*grpc.ClientConn, streams, count, size int) (result, error) {
	data := make([]byte, size)
	for i := range data {
		data[i] = byte(-i)
	}
	samples := make([]time.Duration, count)
	width := len(conns) * streams
	warmup, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	var ready, done sync.WaitGroup
	ready.Add(width)
	begin := make(chan struct{})
	var warmupErr error
	var firstError sync.Once
	var next, failures atomic.Int64
	// Reserve the first round for every stream, then let each take the next
	// request as soon as its previous one completes.
	next.Store(int64(width))
	for slot := range width {
		client := echo.NewEchoClient(conns[slot%len(conns)])
		done.Go(func() {
			in := &echo.Packet{Data: data, Seq: uint32(slot + 1)}
			if err := unary(warmup, client, in); err != nil {
				firstError.Do(func() { warmupErr = err })
			}
			ready.Done()
			<-begin
			if warmupErr != nil {
				return
			}
			for i := slot; i < count; i = int(next.Add(1)) - 1 {
				// Distinguish every measured call, including two on the same stream slot.
				in.Seq = uint32(i + 1)
				start := time.Now()
				err := unary(context.Background(), client, in)
				samples[i] = time.Since(start)
				if err != nil {
					failures.Add(1)
					firstError.Do(func() { fmt.Fprintln(os.Stderr, err) })
				}
			}
		})
	}
	ready.Wait()
	cancel()
	start := time.Now()
	close(begin)
	done.Wait()
	elapsed := time.Since(start).Seconds()
	if warmupErr != nil {
		return result{}, fmt.Errorf("warmup: %w", warmupErr)
	}

	slices.Sort(samples)
	percentile := func(q float64) float64 {
		index := int(math.Ceil(q*float64(count))) - 1
		return float64(samples[index]) / float64(time.Microsecond)
	}
	errors := failures.Load()
	return result{
		Count: count, Errors: errors, Elapsed: elapsed,
		RPS: float64(int64(count)-errors) / elapsed,
		P50: percentile(.5), P95: percentile(.95), P99: percentile(.99), P999: percentile(.999),
	}, nil
}
