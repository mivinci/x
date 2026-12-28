// Copyright 2026 The libx++ Authors. All rights reserved.
// Use of this source code is governed by a MIT license that can be
// found in the LICENSE file.

// Run the same checked, closed-loop workload against each server binary.
package main

import (
	"bytes"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"math"
	"net/http"
	"net/http/httptrace"
	"os"
	"sort"
	"strconv"
	"sync"
	"sync/atomic"
	"time"
)

type workload struct {
	path string
	want []byte
	post bool
}

func requestFor(name string, index int) workload {
	switch name {
	case "ping":
		return workload{"/ping", []byte("pong"), false}
	case "compute":
		return workload{"/compute?seed=42", []byte("802374099654017066"), false}
	case "mixed":
		if index%16 == 0 {
			return requestFor("compute", index)
		}
		return requestFor("ping", index)
	case "post":
		return workload{"/echo", bytes.Repeat([]byte("a\x00bc"), 16384), true}
	}
	size, err := strconv.Atoi(name)
	if err != nil || size < 1 || size > 1048576 {
		panic("unknown workload")
	}
	return workload{"/echo?size=" + name, bytes.Repeat([]byte("x"), size), false}
}

type client struct {
	http.Client
	opened atomic.Int64
}

func (c *client) run(base string, job workload, h2 bool, buf []byte) error {
	var body io.Reader
	method := http.MethodGet
	if job.post {
		method, body = http.MethodPost, bytes.NewReader(job.want)
	}
	req, err := http.NewRequest(method, base+job.path, body)
	if err != nil {
		return err
	}
	trace := &httptrace.ClientTrace{GotConn: func(info httptrace.GotConnInfo) {
		if !info.Reused {
			c.opened.Add(1)
		}
	}}
	resp, err := c.Do(req.WithContext(httptrace.WithClientTrace(req.Context(), trace)))
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	if resp.StatusCode != 200 || (resp.ProtoMajor == 2) != h2 {
		return fmt.Errorf("unexpected %s %s", resp.Proto, resp.Status)
	}
	n, err := io.ReadFull(resp.Body, buf[:len(job.want)+1])
	if err != io.ErrUnexpectedEOF || n != len(job.want) || !bytes.Equal(buf[:n], job.want) {
		return fmt.Errorf("unexpected response of %d bytes, expected %d (%v)", n, len(job.want), err)
	}
	return nil
}

type result struct {
	Count               int
	Errors              int
	Connections         int64
	Elapsed             float64
	RPS                 float64
	P50, P95, P99, P999 float64
	ShortP99            float64
}

func quantile(samples []int64, q float64) float64 {
	return float64(samples[int(math.Ceil(float64(len(samples))*q))-1]) / 1e3
}

func main() {
	base := flag.String("url", "", "server origin")
	cert := flag.String("ca", "", "trusted PEM file for TLS")
	h2 := flag.Bool("h2", false, "require HTTP/2")
	short := flag.Bool("short", false, "open one connection per request")
	conns := flag.Int("c", 8, "connections")
	streams := flag.Int("m", 1, "concurrent streams per connection")
	n := flag.Int("n", 8192, "measured requests")
	scenario := flag.String("case", "ping", "ping, compute, mixed, post or GET bytes")
	flag.Parse()
	if *conns < 1 || *streams < 1 || *n < *conns**streams || (*h2 && *short) || (!*h2 && *streams != 1) {
		panic("invalid connection or stream budget")
	}
	tlsConfig := &tls.Config{}
	if *cert != "" {
		data, err := os.ReadFile(*cert)
		if err != nil {
			panic(err)
		}
		tlsConfig.RootCAs = x509.NewCertPool()
		if !tlsConfig.RootCAs.AppendCertsFromPEM(data) {
			panic("invalid CA")
		}
	}
	var protocols http.Protocols
	protocols.SetHTTP1(!*h2)
	protocols.SetHTTP2(*h2)
	first, normal := requestFor(*scenario, 0), requestFor(*scenario, 1)
	clients := make([]*client, *conns)
	for i := range clients {
		transport := &http.Transport{
			Protocols: &protocols, TLSClientConfig: tlsConfig,
			MaxConnsPerHost: 1, DisableKeepAlives: *short, DisableCompression: true,
		}
		clients[i] = &client{Client: http.Client{
			Transport: transport, Timeout: 10 * time.Second,
			CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse },
		}}
	}
	width := *conns * *streams
	times := make([]int64, *n)
	var ready, done sync.WaitGroup
	ready.Add(width)
	done.Add(width)
	begin := make(chan struct{})
	var failures, submitted atomic.Int64
	var firstError sync.Once
	for slot := 0; slot < width; slot++ {
		go func(slot int) {
			defer done.Done()
			c := clients[slot%*conns]
			buf := make([]byte, max(len(first.want), len(normal.want))+1)
			// Bring up every connection and exercise each stream before timing.
			for i := 0; i < 4; i++ {
				if err := c.run(*base, normal, *h2, buf); err != nil {
					panic(err)
				}
			}
			ready.Done()
			<-begin
			for {
				i := int(submitted.Add(1)) - 1
				if i >= *n {
					return
				}
				job := normal
				if i%16 == 0 {
					job = first
				}
				before := time.Now()
				err := c.run(*base, job, *h2, buf)
				times[i] = time.Since(before).Nanoseconds()
				if err != nil {
					failures.Add(1)
					firstError.Do(func() { fmt.Fprintln(os.Stderr, err) })
				}
			}
		}(slot)
	}
	ready.Wait()
	start := time.Now()
	close(begin)
	done.Wait()
	elapsed := time.Since(start).Seconds()
	out := result{Count: *n, Errors: int(failures.Load()), Elapsed: elapsed}
	for _, c := range clients {
		out.Connections += c.opened.Load()
		c.CloseIdleConnections()
	}
	expected := int64(*conns)
	if *short {
		expected = int64(*n + 4*width)
	}
	out.RPS = float64(*n-out.Errors) / elapsed
	if *scenario == "mixed" {
		var fast []int64
		for i, t := range times {
			if i%16 != 0 {
				fast = append(fast, t)
			}
		}
		if len(fast) > 0 {
			sort.Slice(fast, func(i, j int) bool { return fast[i] < fast[j] })
			out.ShortP99 = quantile(fast, .99)
		}
	}
	sort.Slice(times, func(i, j int) bool { return times[i] < times[j] })
	out.P50, out.P95 = quantile(times, .5), quantile(times, .95)
	out.P99, out.P999 = quantile(times, .99), quantile(times, .999)
	if err := json.NewEncoder(os.Stdout).Encode(out); err != nil {
		panic(err)
	}
	if out.Errors != 0 || out.Connections != expected {
		fmt.Fprintf(os.Stderr, "expected %d connections including warmup, got %d; failures %d\n", expected, out.Connections, out.Errors)
		os.Exit(1)
	}
}
