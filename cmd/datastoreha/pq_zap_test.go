// Copyright 2025-2026 Hanzo AI Inc. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.

package main

import (
	"bufio"
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"errors"
	"io"
	"math/big"
	"net"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"hanzo.ai/ha/lease"
	"zap-proto.io/go/transport"
)

func generateTestTLS(t *testing.T) (serverTLS *tls.Config, caPool *x509.CertPool) {
	t.Helper()

	caKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("generate CA key: %v", err)
	}
	caTmpl := &x509.Certificate{
		SerialNumber:          big.NewInt(1),
		Subject:               pkix.Name{CommonName: "hanzo-datastore-test-ca"},
		NotBefore:             time.Now().Add(-time.Hour),
		NotAfter:              time.Now().Add(24 * time.Hour),
		KeyUsage:              x509.KeyUsageCertSign | x509.KeyUsageCRLSign,
		BasicConstraintsValid: true,
		IsCA:                  true,
	}
	caDER, err := x509.CreateCertificate(rand.Reader, caTmpl, caTmpl, &caKey.PublicKey, caKey)
	if err != nil {
		t.Fatalf("create CA cert: %v", err)
	}
	caCert, err := x509.ParseCertificate(caDER)
	if err != nil {
		t.Fatalf("parse CA cert: %v", err)
	}

	srvKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("generate server key: %v", err)
	}
	srvTmpl := &x509.Certificate{
		SerialNumber: big.NewInt(2),
		Subject:      pkix.Name{CommonName: "localhost"},
		DNSNames:     []string{"localhost"},
		IPAddresses:  []net.IP{net.ParseIP("127.0.0.1")},
		NotBefore:    time.Now().Add(-time.Hour),
		NotAfter:     time.Now().Add(24 * time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
	}
	srvDER, err := x509.CreateCertificate(rand.Reader, srvTmpl, caCert, &srvKey.PublicKey, caKey)
	if err != nil {
		t.Fatalf("create server cert: %v", err)
	}

	srvCert := tls.Certificate{
		Certificate: [][]byte{srvDER, caDER},
		PrivateKey:  srvKey,
	}
	pool := x509.NewCertPool()
	pool.AddCert(caCert)

	return &tls.Config{Certificates: []tls.Certificate{srvCert}}, pool
}

func startEchoBackend(t *testing.T) (addr string, backendHits *atomic.Int64) {
	t.Helper()
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen echo backend: %v", err)
	}
	var hits atomic.Int64
	var wg sync.WaitGroup

	go func() {
		for {
			c, err := ln.Accept()
			if err != nil {
				return
			}
			hits.Add(1)
			wg.Add(1)
			go func(conn net.Conn) {
				defer wg.Done()
				defer conn.Close()
				_, _ = io.Copy(conn, conn)
			}(c)
		}
	}()

	t.Cleanup(func() {
		_ = ln.Close()
		wg.Wait()
	})
	return ln.Addr().String(), &hits
}

func TestPQZAPGatewayPositiveAndRejectsClassicalAndFencedWrites(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	serverTLS, caPool := generateTestTLS(t)
	backendAddr, backendHits := startEchoBackend(t)

	// Wire gateway directly to a real Quasar HA Supervisor so write fencing is tested end-to-end.
	fakeDS := newFakeDatastoreHTTP(t)
	store := lease.NewMemoryStore("quasar-pq")
	cfg := testBaseConfig("ds-pq-1", "127.0.0.1:9000", fakeDS.URL())
	hook, err := NewHTTPDatastoreFenceHook(HTTPFenceHookConfig{
		HTTPAddr:      cfg.HTTPAddr,
		ReplicaID:     cfg.NodeID,
		FenceDB:       cfg.FenceDB,
		WriterProfile: cfg.WriterProfile,
	})
	if err != nil {
		t.Fatalf("NewHTTPDatastoreFenceHook: %v", err)
	}
	sup, err := NewSupervisor(cfg, store, hook, SupervisorOptions{PQZAPEnabled: true})
	if err != nil {
		t.Fatalf("NewSupervisor: %v", err)
	}
	if err := sup.Step(ctx); err != nil {
		t.Fatalf("initial promote Step: %v", err)
	}
	if !sup.Status().WriteAuthorized {
		t.Fatal("expected supervisor WriteAuthorized=true after initial promotion")
	}

	gw, err := NewPQZAPGateway(PQZAPGatewayConfig{
		ListenAddr:      "127.0.0.1:0",
		BackendAddr:     backendAddr,
		TLSConfig:       serverTLS,
		FenceWrites:     true,
		WriteAuthorized: func() bool { return sup.Status().WriteAuthorized },
	})
	if err != nil {
		t.Fatalf("NewPQZAPGateway: %v", err)
	}
	sup.SetOnDemote(gw.EvictFencedConns)

	serveDone := make(chan error, 1)
	go func() {
		serveDone <- gw.Serve(ctx)
	}()
	t.Cleanup(func() {
		cancel()
		_ = gw.Close()
		<-serveDone
	})

	addr := gw.Addr().String()

	// 1. POSITIVE: PQ client (TLS 1.3 + X25519MLKEM768) connects, verifies PQ state, round-trips payload.
	pqClientCfg := transport.PQTLSConfig(&tls.Config{
		RootCAs:    caPool,
		ServerName: "localhost",
	})
	conn, err := tls.DialWithDialer(&net.Dialer{Timeout: 3 * time.Second}, "tcp", addr, pqClientCfg)
	if err != nil {
		t.Fatalf("PQ client dial failed: %v", err)
	}
	st := conn.ConnectionState()
	if st.Version != tls.VersionTLS13 {
		t.Fatalf("negotiated TLS version = %#x, want TLS 1.3 (%#x)", st.Version, tls.VersionTLS13)
	}
	if st.CurveID != tls.X25519MLKEM768 {
		t.Fatalf("negotiated curve = %v, want X25519MLKEM768", st.CurveID)
	}
	if err := transport.VerifyPQTLSState(&st); err != nil {
		t.Fatalf("VerifyPQTLSState failed: %v", err)
	}

	const payload = "hanzo-datastore-pq-zap-roundtrip\n"
	if _, err := io.WriteString(conn, payload); err != nil {
		t.Fatalf("write PQ payload: %v", err)
	}
	line, err := bufio.NewReader(conn).ReadString('\n')
	if err != nil {
		t.Fatalf("read echoed PQ payload: %v", err)
	}
	if line != payload {
		t.Fatalf("echoed payload = %q, want %q", line, payload)
	}

	// Keep this connection open to also verify EvictFencedConns severs active writers on demotion.
	activeWriterConn := conn

	// 2. NEGATIVE: Classical-only X25519 client MUST be rejected at TLS handshake.
	for _, tc := range []struct {
		name  string
		curve tls.CurveID
	}{
		{name: "X25519", curve: tls.X25519},
		{name: "P256", curve: tls.CurveP256},
	} {
		t.Run("RejectClassical_"+tc.name, func(t *testing.T) {
			classicalCfg := &tls.Config{
				RootCAs:          caPool,
				ServerName:       "localhost",
				MinVersion:       tls.VersionTLS13,
				CurvePreferences: []tls.CurveID{tc.curve},
			}
			c, err := tls.DialWithDialer(&net.Dialer{Timeout: 3 * time.Second}, "tcp", addr, classicalCfg)
			if err == nil {
				// Even if Dial returned before TLS alert was read, Handshake/Read MUST fail.
				_ = c.SetDeadline(time.Now().Add(2 * time.Second))
				_, rwErr := c.Write([]byte("should-fail\n"))
				if rwErr == nil {
					buf := make([]byte, 32)
					_, rwErr = c.Read(buf)
				}
				_ = c.Close()
				if rwErr == nil {
					t.Fatalf("classical-only %s client unexpectedly succeeded through PQ ZAP listener", tc.name)
				}
			}
		})
	}

	// 3. NEGATIVE: Demote supervisor via quorum loss -> existing writer evicted & new writer REFUSED!
	store.SetAvailable(false)
	if err := sup.Step(ctx); !errors.Is(err, lease.ErrQuorumLost) {
		t.Fatalf("expected ErrQuorumLost on partition, got %v", err)
	}
	if sup.Status().WriteAuthorized {
		t.Fatal("expected WriteAuthorized=false after demotion")
	}

	// Previously open writer connection MUST be severed by OnDemote -> EvictFencedConns.
	_ = activeWriterConn.SetReadDeadline(time.Now().Add(2 * time.Second))
	buf := make([]byte, 16)
	if n, err := activeWriterConn.Read(buf); err == nil {
		t.Fatalf("expected active writer connection closed on demotion, read %d bytes", n)
	}
	_ = activeWriterConn.Close()

	// New PQ writer connection MUST be refused fail-closed before dialing backend!
	hitsBefore := backendHits.Load()
	fencedConn, err := tls.DialWithDialer(&net.Dialer{Timeout: 3 * time.Second}, "tcp", addr, pqClientCfg)
	if err == nil {
		_ = fencedConn.SetDeadline(time.Now().Add(2 * time.Second))
		_, _ = io.WriteString(fencedConn, "fenced-write-must-not-reach-backend\n")
		reply, readErr := io.ReadAll(fencedConn)
		_ = fencedConn.Close()
		if readErr == nil && len(reply) > 0 {
			t.Fatalf("fenced writer unexpectedly received backend reply: %q", string(reply))
		}
	}

	// Wait briefly for server handler goroutine to record RejectedFenced.
	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		if gw.Stats().RejectedFenced >= 1 {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	stats := gw.Stats()
	if stats.RejectedFenced < 1 {
		t.Fatalf("expected RejectedFenced >= 1 after demotion, got %+v", stats)
	}
	if backendHits.Load() != hitsBefore {
		t.Fatalf("fenced connection reached loopback backend (hits %d -> %d)", hitsBefore, backendHits.Load())
	}
}

func TestPQZAPGatewayFailClosedValidation(t *testing.T) {
	if _, err := NewPQZAPGateway(PQZAPGatewayConfig{
		ListenAddr:  "127.0.0.1:0",
		BackendAddr: "127.0.0.1:9999",
		TLSConfig:   nil,
	}); !errors.Is(err, ErrInvalidConfig) {
		t.Fatalf("expected ErrInvalidConfig without TLS cert, got %v", err)
	}

	serverTLS, _ := generateTestTLS(t)
	if _, err := NewPQZAPGateway(PQZAPGatewayConfig{
		ListenAddr:      "127.0.0.1:0",
		BackendAddr:     "127.0.0.1:9999",
		TLSConfig:       serverTLS,
		FenceWrites:     true,
		WriteAuthorized: nil,
	}); !errors.Is(err, ErrInvalidConfig) {
		t.Fatalf("expected ErrInvalidConfig when FenceWrites=true and WriteAuthorized=nil, got %v", err)
	}
}
