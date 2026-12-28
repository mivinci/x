/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * echo_server.go - Go net/http echo server for comparison benchmarking
 *
 * Mirrors echo_server.cpp (xpp::http::Server) route-for-route:
 *   GET  /ping           → 200 "pong"           (minimal response — pure QPS)
 *   GET  /echo?size=N    → 200 with N bytes of 'x' (payload throughput)
 *   POST /echo           → 200 echoing the request body
 *   GET  /compute?seed=N → 200 decimal LCG result
 *
 * Usage: go run echo_server.go [port [workers [cert.pem key.pem]]]
 *   Default port: 8080; port 0 selects a free port and reports it.
 *   workers sets GOMAXPROCS. Supply cert.pem and key.pem to enable HTTPS.
 *   XPP_BENCH_UPSTREAM=http://127.0.0.1:PORT proxies every path upstream.
 */

package main

import (
	"bytes"
	"context"
	"crypto/tls"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/http/httputil"
	"net/url"
	"os"
	"os/signal"
	"runtime"
	"strconv"
	"syscall"
	"time"
)

const maxEchoSize = 1048576

func handlePing(w http.ResponseWriter, r *http.Request) {
	w.Write([]byte("pong"))
}

func handleGetEcho(w http.ResponseWriter, r *http.Request) {
	size := 64 // default
	if s := r.URL.Query().Get("size"); s != "" {
		if n, err := strconv.Atoi(s); err == nil && n > 0 {
			size = n
			if size > maxEchoSize {
				size = maxEchoSize
			}
		}
	}
	w.Write(bytes.Repeat([]byte("x"), size))
}

func handlePostEcho(w http.ResponseWriter, r *http.Request) {
	body, err := io.ReadAll(r.Body)
	if err != nil {
		http.Error(w, "read body failed", http.StatusInternalServerError)
		return
	}
	w.Write(body)
}

func handleCompute(w http.ResponseWriter, r *http.Request) {
	v := uint64(1) // reading seed from the request prevents constant folding
	if s := r.URL.Query().Get("seed"); s != "" {
		if n, err := strconv.ParseUint(s, 10, 64); err == nil {
			v = n
		}
	}
	for i := 0; i < 131072; i++ {
		v = v*6364136223846793005 + 1442695040888963407
	}
	w.Write([]byte(strconv.FormatUint(v, 10)))
}

func makeProxy() http.Handler {
	raw := os.Getenv("XPP_BENCH_UPSTREAM")
	target, err := url.Parse(raw)
	if err != nil || (target.Scheme != "http" && target.Scheme != "https") || target.Host == "" {
		fmt.Fprintf(os.Stderr, "Invalid XPP_BENCH_UPSTREAM: %q\n", raw)
		os.Exit(1)
	}
	proxy := &httputil.ReverseProxy{
		Rewrite:       func(r *httputil.ProxyRequest) { r.SetURL(target) },
		FlushInterval: -1,
	}
	// ReverseProxy calls RoundTrip directly, so redirects are never followed.
	// An empty TLSNextProto map keeps HTTPS upstreams on HTTP/1.1.
	proxy.Transport = &http.Transport{
		DisableCompression:  true,
		ForceAttemptHTTP2:   false,
		TLSNextProto:        make(map[string]func(string, *tls.Conn) http.RoundTripper),
		MaxConnsPerHost:     256,
		MaxIdleConns:        256,
		MaxIdleConnsPerHost: 256,
	}
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		// The upstream transport owns the inbound body until its write
		// completes. Flushing a response must not drain that reader.
		if r.ProtoMajor == 1 && r.ContentLength != 0 {
			if err := http.NewResponseController(w).EnableFullDuplex(); err != nil {
				http.Error(w, err.Error(), http.StatusInternalServerError)
				return
			}
		}
		proxy.ServeHTTP(w, r)
	})
}

func usage() {
	fmt.Fprintf(os.Stderr,
		"Usage: %s [port [workers [cert.pem key.pem]]]\n"+
			"  port: 0-65535 (default 8080, 0 selects a free port)\n"+
			"  workers: positive integer (omit to serve on the listener's loop)\n"+
			"  Supply a PEM certificate and matching private key to enable HTTPS.\n",
		os.Args[0])
	os.Exit(1)
}

func parseUint(s string) (uint64, bool) {
	if s == "" {
		return 0, false
	}
	for i := 0; i < len(s); i++ {
		if s[i] < '0' || s[i] > '9' {
			return 0, false
		}
	}
	v, err := strconv.ParseUint(s, 10, 64)
	return v, err == nil
}

func main() {
	args := os.Args[1:]
	if len(args) == 3 || len(args) > 4 {
		usage()
	}
	port := uint64(8080)
	if len(args) > 0 {
		p, ok := parseUint(args[0])
		if !ok || p > 65535 {
			usage()
		}
		port = p
	}
	if len(args) > 1 {
		w, ok := parseUint(args[1])
		if !ok || w == 0 || w > uint64(int(^uint(0)>>1)) {
			usage()
		}
		runtime.GOMAXPROCS(int(w))
	}
	var certFile, keyFile string
	if len(args) == 4 {
		certFile, keyFile = args[2], args[3]
		if certFile == "" || keyFile == "" {
			usage()
		}
	}

	addr := fmt.Sprintf("0.0.0.0:%d", port)
	ln, err := net.Listen("tcp", addr)
	if err != nil {
		fmt.Fprintf(os.Stderr, "Failed to listen %s: %v\n", addr, err)
		os.Exit(1)
	}
	port = uint64(ln.Addr().(*net.TCPAddr).Port)
	addr = fmt.Sprintf("0.0.0.0:%d", port)

	var handler http.Handler
	if os.Getenv("XPP_BENCH_UPSTREAM") != "" {
		handler = makeProxy()
	} else {
		mux := http.NewServeMux()
		mux.HandleFunc("GET /ping", handlePing)
		mux.HandleFunc("GET /echo", handleGetEcho)
		mux.HandleFunc("POST /echo", handlePostEcho)
		mux.HandleFunc("GET /compute", handleCompute)
		handler = mux
	}

	srv := &http.Server{
		Handler:   handler,
		TLSConfig: &tls.Config{NextProtos: []string{"h2", "http/1.1"}},
	}

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	drained := make(chan error, 1)
	go func() {
		<-ctx.Done()
		stop()
		shutdownCtx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		drained <- srv.Shutdown(shutdownCtx)
	}()

	fmt.Printf("Go echo server listening on %s\n", addr)
	fmt.Printf("  GET  /ping           → 200 \"pong\"\n")
	fmt.Printf("  GET  /echo?size=N    → 200 with N bytes\n")
	fmt.Printf("  POST /echo           → 200 echo body\n")
	fmt.Printf("  GET  /compute?seed=N → 200 decimal LCG result\n")
	if raw := os.Getenv("XPP_BENCH_UPSTREAM"); raw != "" {
		fmt.Printf("  proxy → %s\n", raw)
	}

	if certFile != "" {
		err = srv.ServeTLS(ln, certFile, keyFile)
	} else {
		err = srv.Serve(ln)
	}
	if errors.Is(err, http.ErrServerClosed) {
		err = <-drained
	}
	if err != nil {
		fmt.Fprintf(os.Stderr, "HTTP service failed: %v\n", err)
		os.Exit(1)
	}
	if path := os.Getenv("XPP_BENCH_ALLOC_LOG"); path != "" {
		var stats runtime.MemStats
		runtime.ReadMemStats(&stats)
		record := fmt.Sprintf("%d %d\n", stats.Mallocs, stats.TotalAlloc)
		if err := os.WriteFile(path, []byte(record), 0600); err != nil {
			panic(err)
		}
	}
}
