// Copyright 2026 The libx++ Authors. All rights reserved.
// Use of this source code is governed by a MIT license that can be
// found in the LICENSE file.

package main

import (
	"bytes"
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math"
	"net"
	"net/http"
	"net/url"
	"os"
	"slices"
	"sync"
	"time"

	"github.com/quic-go/quic-go"
	"github.com/quic-go/quic-go/http3"
	"github.com/quic-go/quic-go/quicvarint"
	wt "github.com/quic-go/webtransport-go"
)

const timeout = 10 * time.Second

type peer struct {
	*wt.Session
	conn    quic.Connection
	socket  *net.UDPConn
	dialer  wt.Dialer
	control http3.Stream
	quarter uint64
}

func dialPeer(u *url.URL, roots *x509.CertPool) (*peer, error) {
	// Keep localhost in :authority and TLS while targeting the IPv4 listener.
	ctx, cancel := context.WithTimeout(context.Background(), timeout)
	defer cancel()
	tlsConfig := &tls.Config{
		RootCAs: roots, ServerName: u.Hostname(), NextProtos: []string{http3.NextProtoH3},
	}
	config := &quic.Config{EnableDatagrams: true, MaxIdleTimeout: timeout}
	remote, err := net.ResolveUDPAddr("udp4", "127.0.0.1:"+u.Port())
	if err != nil {
		return nil, err
	}
	// A wildcard dual-stack socket on macOS can get a port already in use
	// on IPv4 loopback. Reserve the exact local address that receives replies.
	socket, err := net.ListenUDP("udp4", &net.UDPAddr{IP: remote.IP})
	if err != nil {
		return nil, err
	}
	conn, err := quic.DialEarly(ctx, socket, remote, tlsConfig, config)
	if err != nil {
		socket.Close()
		return nil, err
	}
	// This version waits for SETTINGS on the connection even after Dial's context expires.
	stop := context.AfterFunc(ctx, func() { conn.CloseWithError(1, "timeout") })
	defer stop()
	p := &peer{conn: conn, socket: socket}
	p.dialer.RoundTripper = &http3.RoundTripper{
		DisableCompression: true,
		Dial: func(context.Context, string, *tls.Config, *quic.Config) (quic.EarlyConnection, error) {
			return conn, nil
		},
	}
	resp, session, err := p.dialer.Dial(ctx, u.String(), http.Header{"Origin": {origin}})
	if err == nil &&
		!slices.Equal(resp.Header.Values("Sec-Webtransport-Http3-Draft"), []string{"draft02"}) {
		err = errors.New("expected draft02 response")
	}
	if err != nil {
		p.close()
		return nil, err
	}
	p.Session = session
	p.control = resp.Body.(http3.HTTPStreamer).HTTPStream()
	p.quarter = uint64(p.control.StreamID()) / 4
	return p, nil
}

func (p *peer) close() {
	p.dialer.Close()
	p.conn.CloseWithError(quic.ApplicationErrorCode(http3.ErrCodeNoError), "")
	p.socket.Close()
}

func client(target, ca, mode string, sessions, streams, count, size int) error {
	u, err := url.Parse(target)
	if err != nil || u.Scheme != "https" || u.Hostname() != "localhost" || u.Port() == "" ||
		u.User != nil || u.RequestURI() != "/echo" || u.Fragment != "" {
		return errors.New("expected https://localhost:PORT/echo")
	}
	pem, err := os.ReadFile(ca)
	if err != nil {
		return err
	}
	roots := x509.NewCertPool()
	if !roots.AppendCertsFromPEM(pem) {
		return errors.New("invalid PEM CA")
	}
	// Dial in order, one CONNECT per QUIC connection. Each duration includes draft negotiation.
	peers := make([]*peer, sessions)
	connect := make([]float64, sessions)
	for i := range peers {
		start := time.Now()
		p, err := dialPeer(u, roots)
		if err != nil {
			return fmt.Errorf("session %d: %w", i, err)
		}
		connect[i] = float64(time.Since(start)) / 1e3
		defer p.close()
		peers[i] = p
	}
	result := make(map[string]any)
	switch mode {
	case "check":
		p := peers[0]
		data := bytes.Repeat([]byte{0, 1, 0xff, 0x41, 0x54}, 1024)
		for _, kind := range []string{"bidi", "uni"} {
			if err := p.finishedEcho(kind, data, make([]byte, len(data))); err != nil {
				return fmt.Errorf("%s: %w", kind, err)
			}
			result[kind] = 1
		}
		if err := p.datagram(data[:512]); err != nil {
			return fmt.Errorf("datagram: %w", err)
		}
		result["datagram"] = 1
	case "load":
		for _, width := range slices.Compact([]int{1, streams}) {
			sample, err := measure(peers, "bidi", width, count, size)
			if err != nil {
				return fmt.Errorf("bidi_%d: %w", width, err)
			}
			result[fmt.Sprintf("bidi_%d", width)] = sample
		}
		result["datagram"], err = measure(peers, "datagram", 1, count, size)
		if err != nil {
			return fmt.Errorf("datagram: %w", err)
		}
	default:
		result, err = measure(peers, mode, streams, count, size)
		if err != nil {
			return fmt.Errorf("%s: %w", mode, err)
		}
	}
	if sessions == 1 {
		result["connect_us"] = connect[0]
	} else {
		result["sessions"] = sessions
		result["streams_per_session"] = streams / sessions
		result["connect_us_by_session"] = connect
	}
	for _, p := range peers {
		if err := p.control.SetWriteDeadline(time.Now().Add(timeout)); err != nil {
			return err
		}
		if err := p.CloseWithError(0, ""); err != nil {
			return err
		}
	}
	return json.NewEncoder(os.Stdout).Encode(result)
}

// A fresh uni stream in each direction, or a half-closed bidi for --check.
func (p *peer) finishedEcho(mode string, data, reply []byte) error {
	ctx, cancel := context.WithTimeout(p.Context(), timeout)
	defer cancel()
	deadline, _ := ctx.Deadline()
	var in wt.ReceiveStream
	var out wt.SendStream
	var err error
	if mode == "uni" {
		out, err = p.OpenUniStreamSync(ctx)
	} else {
		var stream wt.Stream
		stream, err = p.OpenStreamSync(ctx)
		in, out = stream, stream
	}
	if err != nil {
		return err
	}
	if err := out.SetWriteDeadline(deadline); err != nil {
		return err
	}
	if _, err := out.Write(data); err != nil {
		return err
	}
	if err := out.Close(); err != nil {
		return err
	}
	if mode == "uni" {
		in, err = p.AcceptUniStream(ctx)
		if err != nil {
			return err
		}
	}
	if err := in.SetReadDeadline(deadline); err != nil {
		return err
	}
	if err := readEcho(in, data, reply); err != nil {
		return err
	}
	return expectFIN(in)
}

func (p *peer) datagram(data []byte) error {
	packet := quicvarint.Append(make([]byte, 0, len(data)+8), p.quarter)
	if err := p.conn.SendDatagram(append(packet, data...)); err != nil {
		return err
	}
	ctx, cancel := context.WithTimeout(p.Context(), timeout)
	defer cancel()
	got, err := p.conn.ReceiveDatagram(ctx)
	if err != nil {
		return err
	}
	r := bytes.NewBuffer(got)
	id, err := quicvarint.Read(r)
	if err != nil || id != p.quarter || !bytes.Equal(r.Bytes(), data) {
		return errors.New("datagram echo mismatch")
	}
	return nil
}

func readEcho(stream wt.ReceiveStream, data, reply []byte) error {
	if _, err := io.ReadFull(stream, reply); err != nil {
		return err
	}
	if !bytes.Equal(data, reply) {
		return fmt.Errorf("stream %d echo mismatch", stream.StreamID())
	}
	return nil
}

func expectFIN(stream wt.ReceiveStream) error {
	var extra [1]byte
	n, err := stream.Read(extra[:])
	if n != 0 || err != io.EOF {
		return fmt.Errorf("expected FIN on stream %d, got %d bytes (%v)", stream.StreamID(), n, err)
	}
	return nil
}

// Warm each slot once. Bidi streams persist through the timed loop.
func measure(peers []*peer, mode string, window, count, size int) (map[string]any, error) {
	samples := make([]time.Duration, count)
	var streams []wt.Stream
	if mode == "bidi" {
		streams = make([]wt.Stream, window)
		for slot := range streams {
			stream, err := peers[slot%len(peers)].OpenStream()
			if err != nil {
				return nil, err
			}
			streams[slot] = stream
		}
	}
	data := make([]byte, window*size)
	reply := make([]byte, window*size)
	for i := range data {
		data[i] = byte(i)
	}
	run := func(slot, seq int) error {
		offset := slot * size
		payload := data[offset : offset+size]
		response := reply[offset : offset+size]
		binary.LittleEndian.PutUint64(payload, uint64(seq))
		switch mode {
		case "datagram":
			return peers[0].datagram(payload)
		case "uni":
			return peers[0].finishedEcho(mode, payload, response)
		}
		stream := streams[slot]
		if err := stream.SetDeadline(time.Now().Add(timeout)); err != nil {
			return err
		}
		if _, err := stream.Write(payload); err != nil {
			return err
		}
		return readEcho(stream, payload, response)
	}
	for i := range window {
		if err := run(i, count+i); err != nil {
			return nil, fmt.Errorf("warmup %d: %w", i, err)
		}
	}
	// All slots share one start and one sample array, even across connections.
	var ready sync.WaitGroup
	ready.Add(window)
	begin, done := make(chan struct{}), make(chan error, window)
	var start time.Time
	finished := make([]time.Duration, window)
	for slot := range window {
		go func() {
			ready.Done()
			<-begin
			for i := slot; i < count; i += window {
				sent := time.Now()
				if err := run(slot, i); err != nil {
					done <- fmt.Errorf("request %d: %w", i, err)
					return
				}
				samples[i] = time.Since(sent)
			}
			finished[slot] = time.Since(start)
			done <- nil
		}()
	}
	ready.Wait()
	start = time.Now()
	close(begin)
	var failure error
	for range window {
		if err := <-done; err != nil && failure == nil {
			failure = err
			// Unblock outstanding reads and writes on every connection before joining.
			for _, p := range peers {
				p.conn.CloseWithError(1, "echo failed")
			}
		}
	}
	if failure != nil {
		return nil, failure
	}
	elapsed := slices.Max(finished).Seconds()
	deadline := time.Now().Add(timeout)
	for _, stream := range streams {
		if err := stream.SetReadDeadline(deadline); err != nil {
			return nil, err
		}
		if err := stream.Close(); err != nil {
			return nil, err
		}
	}
	for _, stream := range streams {
		if err := expectFIN(stream); err != nil {
			return nil, err
		}
	}
	slices.Sort(samples)
	percentile := func(q float64) float64 {
		return float64(samples[int(math.Ceil(q*float64(count)))-1]) / 1e3
	}
	rate := float64(count) / elapsed
	return map[string]any{
		"count": count, "size": size, "concurrency": window, "elapsed_s": elapsed,
		"ops_per_s": rate, "mib_per_s": rate * float64(size) / (1 << 20),
		"p50_us": percentile(.5), "p95_us": percentile(.95),
		"p99_us": percentile(.99), "p999_us": percentile(.999),
	}, nil
}
