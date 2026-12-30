// Copyright 2026 The libx++ Authors. All rights reserved.
// Use of this source code is governed by a MIT license that can be
// found in the LICENSE file.

package main

import (
	"context"
	"database/sql"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"math"
	"net"
	"os"
	"runtime"
	"slices"
	"strings"
	"sync"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/stdlib"
)

const singleQuery = "SELECT CAST($1 AS BIGINT) + 1 AS n"
const streamQuery = "SELECT CAST($1 AS BIGINT) + n AS value FROM generate_series(1, 64) AS g(n) ORDER BY n"

func openDB(workers int) (*sql.DB, error) {
	url := os.Getenv("XPP_SQL_BENCH_URL")
	if !strings.HasPrefix(url, "postgres://") && !strings.HasPrefix(url, "postgresql://") {
		return nil, errors.New("set XPP_SQL_BENCH_URL to a local PostgreSQL URL")
	}
	config, err := pgx.ParseConfig(url)
	if err != nil {
		return nil, errors.New("invalid XPP_SQL_BENCH_URL")
	}
	if config.Host != "localhost" && !net.ParseIP(config.Host).IsLoopback() {
		return nil, errors.New("XPP_SQL_BENCH_URL must use loopback")
	}
	// Use the same single plaintext endpoint as the Tokio client.
	config.TLSConfig = nil
	config.Fallbacks = nil
	db := stdlib.OpenDB(*config)
	db.SetMaxOpenConns(workers)
	db.SetMaxIdleConns(workers)
	return db, nil
}

type worker struct {
	stmt         *sql.Stmt
	rowsPerQuery int
	samples      []time.Duration
	checksum     int64
	finished     time.Time
}

func (w *worker) execute(i int64) (int64, error) {
	var value int64
	if w.rowsPerQuery == 1 {
		if err := w.stmt.QueryRow(i).Scan(&value); err != nil {
			return 0, errors.New("query or scan failed")
		}
		if value != i+1 {
			return 0, errors.New("unexpected query result")
		}
		return value, nil
	}

	rows, err := w.stmt.Query(i)
	if err != nil {
		return 0, errors.New("query failed")
	}
	defer rows.Close()

	var sum int64
	count := 0
	for rows.Next() {
		count++
		if err := rows.Scan(&value); err != nil {
			return 0, errors.New("scan failed")
		}
		if count > w.rowsPerQuery || value != i+int64(count) {
			return 0, errors.New("unexpected query result")
		}
		sum += value
	}
	if rows.Err() != nil {
		return 0, errors.New("row stream failed")
	}
	if count != w.rowsPerQuery {
		return 0, errors.New("unexpected row count")
	}
	return sum, nil
}

func run(workers, requests, warmup, rowsPerQuery int) error {
	db, err := openDB(workers)
	if err != nil {
		return err
	}
	defer db.Close()

	query := singleQuery
	if rowsPerQuery == 64 {
		query = streamQuery
	}
	// Each statement stays on its own physical connection until all workers finish.
	samples := make([]time.Duration, workers*requests)
	clients := make([]worker, workers)
	ctx, cancel := context.WithCancelCause(context.Background())
	defer cancel(nil)
	for i := range clients {
		conn, err := db.Conn(ctx)
		if err != nil {
			return errors.New("connection failed")
		}
		defer conn.Close()
		stmt, err := conn.PrepareContext(ctx, query)
		if err != nil {
			return errors.New("prepare failed")
		}
		defer stmt.Close()
		clients[i] = worker{
			stmt:         stmt,
			rowsPerQuery: rowsPerQuery,
			samples:      samples[i*requests : (i+1)*requests],
		}
	}

	var ready, done sync.WaitGroup
	ready.Add(workers)
	done.Add(workers)
	begin := make(chan struct{})
	for slot := range clients {
		client := &clients[slot]
		go func() {
			defer done.Done()
			for i := range warmup {
				if _, err := client.execute(int64(i)); err != nil {
					cancel(err)
					break
				}
			}
			ready.Done()
			<-begin
			if ctx.Err() != nil {
				return
			}
			for i := range client.samples {
				start := time.Now()
				sum, err := client.execute(int64(i))
				if err != nil {
					cancel(err)
					return
				}
				client.samples[i] = time.Since(start)
				client.checksum += sum
			}
			client.finished = time.Now()
		}()
	}
	ready.Wait()
	start := time.Now()
	close(begin)
	done.Wait()
	if err := context.Cause(ctx); err != nil {
		return err
	}

	var elapsed time.Duration
	var checksum int64
	for _, client := range clients {
		elapsed = max(elapsed, client.finished.Sub(start))
		checksum += client.checksum
	}
	slices.Sort(samples)
	percentile := func(p int) float64 {
		rank := (p*len(samples) + 99) / 100
		return float64(samples[rank-1]) / float64(time.Microsecond)
	}
	return json.NewEncoder(os.Stdout).Encode(map[string]any{
		"runtime": "Go", "workers": workers, "requests": len(samples),
		"warmup": workers * warmup, "rows_per_query": rowsPerQuery,
		"checksum": checksum, "elapsed_ns": elapsed.Nanoseconds(),
		"p50_us": percentile(50), "p95_us": percentile(95), "p99_us": percentile(99),
	})
}

func validCounts(workers, requests, warmup, rows int) bool {
	if min(workers, requests, warmup) <= 0 || (rows != 1 && rows != 64) {
		return false
	}
	// WaitGroup has a signed 32-bit counter. Query counts match the C++ uint32 flags.
	if workers > math.MaxInt32 || uint64(max(requests, warmup)) > math.MaxUint32 ||
		requests > math.MaxInt/100/workers || warmup > math.MaxInt/workers {
		return false
	}
	// Twice the checksum is even and must fit in uint64 for the sum to fit in int64.
	return uint64(requests)+uint64(rows) <= math.MaxUint64/uint64(rows)/uint64(workers*requests)
}

func main() {
	workers := flag.Int("workers", 1, "connections and GOMAXPROCS")
	requests := flag.Int("requests", 2048, "timed queries per connection")
	warmup := flag.Int("warmup", 128, "warmup queries per connection")
	rows := flag.Int("rows", 1, "rows per query (1 or 64)")
	flag.Parse()
	if flag.NArg() != 0 || !validCounts(*workers, *requests, *warmup, *rows) {
		flag.Usage()
		os.Exit(2)
	}
	runtime.GOMAXPROCS(*workers)
	if err := run(*workers, *requests, *warmup, *rows); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
