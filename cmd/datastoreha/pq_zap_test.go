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
	"crypto/mldsa"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/pem"
	"errors"
	"io"
	"math/big"
	"net"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"hanzo.ai/ha/kine"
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

	pki := generateMLDSA65PKI(t)
	serverTLS := &tls.Config{
		Certificates: []tls.Certificate{pki.serverCert},
		ClientCAs:    pki.caPool,
		ClientAuth:   tls.RequireAndVerifyClientCert,
	}
	caPool := pki.caPool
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

	// 1. POSITIVE: Pure-PQ mTLS 1.3 client (MLKEM1024 + ML-DSA-65) connects, verifies state, round-trips payload.
	pqClientCfg := transport.PurePQTLSConfig(&tls.Config{
		RootCAs:      caPool,
		Certificates: []tls.Certificate{pki.clientCert},
		ServerName:   "localhost",
	})
	conn, err := tls.DialWithDialer(&net.Dialer{Timeout: 3 * time.Second}, "tcp", addr, pqClientCfg)
	if err != nil {
		t.Fatalf("Pure-PQ client dial failed: %v", err)
	}
	st := conn.ConnectionState()
	if st.Version != tls.VersionTLS13 {
		t.Fatalf("negotiated TLS version = %#x, want TLS 1.3 (%#x)", st.Version, tls.VersionTLS13)
	}
	if st.CurveID != tls.MLKEM1024 {
		t.Fatalf("negotiated curve = %v, want MLKEM1024", st.CurveID)
	}
	if err := transport.VerifyPurePQTLSState(&st); err != nil {
		t.Fatalf("VerifyPurePQTLSState failed: %v", err)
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

	// 2. NEGATIVE: Classical-only and hybrid X25519MLKEM768 clients MUST be rejected at TLS handshake.
	for _, tc := range []struct {
		name  string
		curve tls.CurveID
	}{
		{name: "X25519", curve: tls.X25519},
		{name: "P256", curve: tls.CurveP256},
		{name: "X25519MLKEM768", curve: tls.X25519MLKEM768},
	} {
		t.Run("RejectNonMLKEM1024_"+tc.name, func(t *testing.T) {
			classicalCfg := &tls.Config{
				RootCAs:          caPool,
				Certificates:     []tls.Certificate{pki.clientCert},
				ServerName:       "localhost",
				MinVersion:       tls.VersionTLS13,
				CurvePreferences: []tls.CurveID{tc.curve},
			}
			c, err := tls.DialWithDialer(&net.Dialer{Timeout: 3 * time.Second}, "tcp", addr, classicalCfg)
			if err == nil {
				_ = c.SetDeadline(time.Now().Add(2 * time.Second))
				_, rwErr := c.Write([]byte("should-fail\n"))
				if rwErr == nil {
					buf := make([]byte, 32)
					_, rwErr = c.Read(buf)
				}
				_ = c.Close()
				if rwErr == nil {
					t.Fatalf("non-MLKEM1024 %s client unexpectedly succeeded through Pure-PQ ZAP listener", tc.name)
				}
			}
		})
	}

	// Plaintext TCP and missing client cert MUST also be rejected.
	if raw, derr := net.DialTimeout("tcp", addr, 2*time.Second); derr == nil {
		_ = raw.SetDeadline(time.Now().Add(time.Second))
		_, _ = io.WriteString(raw, "plaintext-probe\n")
		reply, _ := io.ReadAll(raw)
		_ = raw.Close()
		if len(reply) > 0 {
			t.Fatalf("plaintext client unexpectedly received reply: %q", reply)
		}
	}
	noCertCfg := transport.PurePQTLSConfig(&tls.Config{RootCAs: caPool, ServerName: "localhost"})
	if c, derr := tls.DialWithDialer(&net.Dialer{Timeout: 2 * time.Second}, "tcp", addr, noCertCfg); derr == nil {
		_ = c.SetDeadline(time.Now().Add(time.Second))
		_, _ = io.WriteString(c, "no-cert\n")
		reply, _ := io.ReadAll(c)
		_ = c.Close()
		if len(reply) > 0 {
			t.Fatalf("client without mTLS cert unexpectedly received reply: %q", reply)
		}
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

type testMLDSA65PKI struct {
	caCertPath     string
	serverCertPath string
	serverKeyPath  string
	clientCertPath string
	clientKeyPath  string
	caPool         *x509.CertPool
	caCert         *x509.Certificate
	caKey          *mldsa.PrivateKey
	serverCert     tls.Certificate
	clientCert     tls.Certificate
}

func generateMLDSA65PKI(t *testing.T) testMLDSA65PKI {
	t.Helper()
	dir := t.TempDir()

	caKey, err := mldsa.GenerateKey(mldsa.MLDSA65())
	if err != nil {
		t.Fatalf("mldsa.GenerateKey(CA): %v", err)
	}
	caTmpl := &x509.Certificate{
		SerialNumber:          big.NewInt(1),
		Subject:               pkix.Name{CommonName: "hanzo-datastore-pure-pq-ca"},
		NotBefore:             time.Now().Add(-time.Hour),
		NotAfter:              time.Now().Add(24 * time.Hour),
		KeyUsage:              x509.KeyUsageCertSign | x509.KeyUsageCRLSign,
		BasicConstraintsValid: true,
		IsCA:                  true,
	}
	caDER, err := x509.CreateCertificate(rand.Reader, caTmpl, caTmpl, caKey.Public(), caKey)
	if err != nil {
		t.Fatalf("CreateCertificate(ML-DSA-65 CA): %v", err)
	}
	caCert, err := x509.ParseCertificate(caDER)
	if err != nil {
		t.Fatalf("ParseCertificate(CA): %v", err)
	}
	caPEM := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: caDER})
	caPath := filepath.Join(dir, "ca.crt")
	if err := os.WriteFile(caPath, caPEM, 0o600); err != nil {
		t.Fatalf("write ca.crt: %v", err)
	}
	pool := x509.NewCertPool()
	pool.AddCert(caCert)

	writeLeaf := func(name string, serial int64, extUsage x509.ExtKeyUsage) (string, string, tls.Certificate) {
		key, err := mldsa.GenerateKey(mldsa.MLDSA65())
		if err != nil {
			t.Fatalf("mldsa.GenerateKey(%s): %v", name, err)
		}
		tmpl := &x509.Certificate{
			SerialNumber: big.NewInt(serial),
			Subject:      pkix.Name{CommonName: name},
			NotBefore:    time.Now().Add(-time.Hour),
			NotAfter:     time.Now().Add(24 * time.Hour),
			KeyUsage:     x509.KeyUsageDigitalSignature,
			ExtKeyUsage:  []x509.ExtKeyUsage{extUsage},
			DNSNames:     []string{"localhost"},
			IPAddresses:  []net.IP{net.ParseIP("127.0.0.1")},
		}
		der, err := x509.CreateCertificate(rand.Reader, tmpl, caCert, key.Public(), caKey)
		if err != nil {
			t.Fatalf("CreateCertificate(%s): %v", name, err)
		}
		keyDER, err := x509.MarshalPKCS8PrivateKey(key)
		if err != nil {
			t.Fatalf("MarshalPKCS8PrivateKey(%s): %v", name, err)
		}
		certPEM := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})
		keyPEM := pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: keyDER})
		cp := filepath.Join(dir, name+".crt")
		kp := filepath.Join(dir, name+".key")
		if err := os.WriteFile(cp, certPEM, 0o600); err != nil {
			t.Fatalf("write %s.crt: %v", name, err)
		}
		if err := os.WriteFile(kp, keyPEM, 0o600); err != nil {
			t.Fatalf("write %s.key: %v", name, err)
		}
		pair, err := tls.X509KeyPair(certPEM, keyPEM)
		if err != nil {
			t.Fatalf("tls.X509KeyPair(%s): %v", name, err)
		}
		return cp, kp, pair
	}

	srvCertPath, srvKeyPath, srvCert := writeLeaf("server", 2, x509.ExtKeyUsageServerAuth)
	cliCertPath, cliKeyPath, cliCert := writeLeaf("client", 3, x509.ExtKeyUsageClientAuth)

	return testMLDSA65PKI{
		caCertPath:     caPath,
		serverCertPath: srvCertPath,
		serverKeyPath:  srvKeyPath,
		clientCertPath: cliCertPath,
		clientKeyPath:  cliKeyPath,
		caPool:         pool,
		caCert:         caCert,
		caKey:          caKey,
		serverCert:     srvCert,
		clientCert:     cliCert,
	}
}

func writeECDSAP256Files(t *testing.T) (caPath, certPath, keyPath string, serverTLS *tls.Config) {
	t.Helper()
	dir := t.TempDir()
	serverTLS, _ = generateTestTLS(t)
	cert := serverTLS.Certificates[0]
	certPEM := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: cert.Certificate[0]})
	caPEM := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: cert.Certificate[1]})
	keyDER, err := x509.MarshalPKCS8PrivateKey(cert.PrivateKey)
	if err != nil {
		t.Fatalf("MarshalPKCS8PrivateKey(ECDSA): %v", err)
	}
	keyPEM := pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: keyDER})
	caPath = filepath.Join(dir, "ecdsa-ca.crt")
	certPath = filepath.Join(dir, "ecdsa.crt")
	keyPath = filepath.Join(dir, "ecdsa.key")
	if err := os.WriteFile(caPath, caPEM, 0o600); err != nil {
		t.Fatalf("write ecdsa-ca.crt: %v", err)
	}
	if err := os.WriteFile(certPath, certPEM, 0o600); err != nil {
		t.Fatalf("write ecdsa.crt: %v", err)
	}
	if err := os.WriteFile(keyPath, keyPEM, 0o600); err != nil {
		t.Fatalf("write ecdsa.key: %v", err)
	}
	return caPath, certPath, keyPath, serverTLS
}

func TestPurePQ_MLKEM1024_MLDSA65_mTLS_GatewayAndKine(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	pki := generateMLDSA65PKI(t)
	ecdsaCA, ecdsaCertPath, ecdsaKeyPath, ecdsaServerTLS := writeECDSAP256Files(t)
	backendAddr, backendHits := startEchoBackend(t)

	// 1. Auto-detect Pure-PQ when ML-DSA-65 certs are configured (even without DATASTORE_*_PURE_PQ set).
	env := map[string]string{
		"DATASTORE_NODE_ID":           "ds-pure-0",
		"DATASTORE_ADVERTISE_ADDR":    "127.0.0.1:9000",
		"DATASTORE_ZAP_PQ_LISTEN":     "127.0.0.1:0",
		"DATASTORE_ZAP_BACKEND_ADDR":  backendAddr,
		"DATASTORE_ZAP_TLS_CERT":      pki.serverCertPath,
		"DATASTORE_ZAP_TLS_KEY":       pki.serverKeyPath,
		"DATASTORE_ZAP_TLS_CLIENT_CA": pki.caCertPath,
		"DATASTORE_HA_TLS_CA":         pki.caCertPath,
		"DATASTORE_HA_TLS_CERT":       pki.clientCertPath,
		"DATASTORE_HA_TLS_KEY":        pki.clientKeyPath,
	}
	cfg, err := LoadConfigFromEnv(func(k string) string { return env[k] })
	if err != nil {
		t.Fatalf("LoadConfigFromEnv(ML-DSA auto): %v", err)
	}
	zapTLS, zapPurePQ, err := LoadServerTLSConfigForConfig(cfg)
	if err != nil {
		t.Fatalf("LoadServerTLSConfigForConfig(ML-DSA auto): %v", err)
	}
	if !zapPurePQ {
		t.Fatal("expected Pure-PQ auto-enabled for ML-DSA-65 ZAP certs")
	}

	gw, err := NewPQZAPGateway(PQZAPGatewayConfig{
		ListenAddr:      "127.0.0.1:0",
		BackendAddr:     backendAddr,
		TLSConfig:       zapTLS,
		FenceWrites:     true,
		WriteAuthorized: func() bool { return true },
	})
	if err != nil {
		t.Fatalf("NewPQZAPGateway(PurePQ): %v", err)
	}
	if !gw.PurePQ() {
		t.Fatal("expected gw.PurePQ() == true")
	}
	serveDone := make(chan error, 1)
	go func() { serveDone <- gw.Serve(ctx) }()
	t.Cleanup(func() {
		cancel()
		_ = gw.Close()
		<-serveDone
	})

	// 2. POSITIVE: Pure-PQ mTLS (TLS 1.3 + MLKEM1024 + ML-DSA-65) succeeds concurrently under -race.
	clientPureTLS := transport.PurePQTLSConfig(&tls.Config{
		Certificates: []tls.Certificate{pki.clientCert},
		RootCAs:      pki.caPool,
		ServerName:   "localhost",
	})
	const concurrency = 4
	var wg sync.WaitGroup
	wg.Add(concurrency)
	for i := range concurrency {
		go func(idx int) {
			defer wg.Done()
			conn, err := tls.DialWithDialer(&net.Dialer{Timeout: 3 * time.Second}, "tcp", gw.Addr().String(), clientPureTLS)
			if err != nil {
				t.Errorf("worker %d: Pure-PQ mTLS dial failed: %v", idx, err)
				return
			}
			defer conn.Close()
			st := conn.ConnectionState()
			if err := transport.VerifyPurePQTLSState(&st); err != nil {
				t.Errorf("worker %d: VerifyPurePQTLSState failed: %v", idx, err)
				return
			}
			if st.Version != tls.VersionTLS13 || st.CurveID != tls.MLKEM1024 {
				t.Errorf("worker %d: got TLS 0x%x / %v, want TLS 1.3 + MLKEM1024", idx, st.Version, st.CurveID)
				return
			}
			if len(st.PeerCertificates) == 0 || st.PeerCertificates[0].PublicKeyAlgorithm != x509.MLDSA {
				t.Errorf("worker %d: expected x509.MLDSA server cert", idx)
				return
			}
			const payload = "datastore-pure-pq-mlkem1024-mldsa65\n"
			if _, err := io.WriteString(conn, payload); err != nil {
				t.Errorf("worker %d: write failed: %v", idx, err)
				return
			}
			line, err := bufio.NewReader(conn).ReadString('\n')
			if err != nil || line != payload {
				t.Errorf("worker %d: got (%q, %v), want (%q, nil)", idx, line, err, payload)
			}
		}(i)
	}
	wg.Wait()
	if backendHits.Load() != concurrency {
		t.Fatalf("expected %d backend hits for Pure-PQ mTLS, got %d", concurrency, backendHits.Load())
	}

	// 3. NEGATIVE: Pure-PQ gateway MUST REJECT P-256, X25519, and hybrid X25519MLKEM768 KEMs.
	for _, tc := range []struct {
		name  string
		curve tls.CurveID
	}{
		{"CurveP256", tls.CurveP256},
		{"X25519", tls.X25519},
		{"X25519MLKEM768", tls.X25519MLKEM768},
	} {
		t.Run("RejectKEM_"+tc.name, func(t *testing.T) {
			badKEM := &tls.Config{
				MinVersion:       tls.VersionTLS13,
				CurvePreferences: []tls.CurveID{tc.curve},
				Certificates:     []tls.Certificate{pki.clientCert},
				RootCAs:          pki.caPool,
				ServerName:       "localhost",
			}
			if conn, err := tls.DialWithDialer(&net.Dialer{Timeout: 2 * time.Second}, "tcp", gw.Addr().String(), badKEM); err == nil {
				_ = conn.SetDeadline(time.Now().Add(time.Second))
				_, _ = io.WriteString(conn, "should-fail\n")
				reply, readErr := io.ReadAll(conn)
				_ = conn.Close()
				if readErr == nil && len(reply) > 0 {
					t.Fatalf("Pure-PQ gateway accepted disallowed KEM %s", tc.name)
				}
			}
		})
	}

	// 4. NEGATIVE: Pure-PQ mTLS gateway MUST REJECT ECDSA P-256 client cert even over MLKEM1024!
	ecdsaCliKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("ecdsa.GenerateKey: %v", err)
	}
	ecdsaCliDER, err := x509.CreateCertificate(rand.Reader, &x509.Certificate{
		SerialNumber: big.NewInt(99),
		Subject:      pkix.Name{CommonName: "datastoreha-p256-client"},
		NotBefore:    time.Now().Add(-time.Hour),
		NotAfter:     time.Now().Add(24 * time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
	}, pki.caCert, &ecdsaCliKey.PublicKey, pki.caKey)
	if err != nil {
		t.Fatalf("CreateCertificate(ECDSA client): %v", err)
	}
	ecdsaCliTLS := &tls.Config{
		MinVersion:       tls.VersionTLS13,
		CurvePreferences: []tls.CurveID{tls.MLKEM1024},
		Certificates:     []tls.Certificate{{Certificate: [][]byte{ecdsaCliDER}, PrivateKey: ecdsaCliKey}},
		RootCAs:          pki.caPool,
		ServerName:       "localhost",
	}
	if conn, err := tls.DialWithDialer(&net.Dialer{Timeout: 2 * time.Second}, "tcp", gw.Addr().String(), ecdsaCliTLS); err == nil {
		_ = conn.SetDeadline(time.Now().Add(time.Second))
		_, _ = io.WriteString(conn, "ecdsa-client\n")
		reply, readErr := io.ReadAll(conn)
		_ = conn.Close()
		if readErr == nil && len(reply) > 0 {
			t.Fatalf("SECURITY VIOLATION: Pure-PQ mTLS gateway accepted ECDSA P-256 client cert: %q", reply)
		}
	}
	if backendHits.Load() != concurrency {
		t.Fatalf("rejected clients must never reach backend: hits=%d want %d", backendHits.Load(), concurrency)
	}

	// 5. NEGATIVE: Unconditional Pure-PQ rejects ECDSA P-256 certs and one-way TLS (missing ClientCAs) without env flags.
	ecdsaWithCA := ecdsaServerTLS.Clone()
	ecdsaWithCA.ClientCAs = pki.caPool
	if _, err := NewPQZAPGateway(PQZAPGatewayConfig{
		ListenAddr:  "127.0.0.1:0",
		BackendAddr: backendAddr,
		TLSConfig:   ecdsaWithCA,
	}); !errors.Is(err, transport.ErrPurePQRequired) {
		t.Fatalf("NewPQZAPGateway(ECDSA) = %v, want transport.ErrPurePQRequired", err)
	}
	if _, err := NewPQZAPGateway(PQZAPGatewayConfig{
		ListenAddr:  "127.0.0.1:0",
		BackendAddr: backendAddr,
		TLSConfig:   &tls.Config{Certificates: []tls.Certificate{pki.serverCert}}, // missing ClientCAs
	}); !errors.Is(err, transport.ErrPurePQRequired) {
		t.Fatalf("NewPQZAPGateway(missing ClientCAs) = %v, want transport.ErrPurePQRequired", err)
	}

	badZAPCfg, err := LoadConfigFromEnv(func(k string) string {
		m := map[string]string{
			"DATASTORE_NODE_ID":           "ds-bad",
			"DATASTORE_ADVERTISE_ADDR":    "127.0.0.1:9000",
			"DATASTORE_ZAP_TLS_CERT":      ecdsaCertPath,
			"DATASTORE_ZAP_TLS_KEY":       ecdsaKeyPath,
			"DATASTORE_ZAP_TLS_CLIENT_CA": ecdsaCA,
		}
		return m[k]
	})
	if err != nil {
		t.Fatalf("LoadConfigFromEnv(ECDSA): %v", err)
	}
	if _, _, err := LoadServerTLSConfigForConfig(badZAPCfg); !errors.Is(err, transport.ErrPurePQRequired) {
		t.Fatalf("LoadServerTLSConfigForConfig(ECDSA) = %v, want ErrPurePQRequired", err)
	}

	// 6. Kine Pure-PQ: auto-detected on ML-DSA certs, explicit DATASTORE_HA_PURE_PQ=true fails closed on nil TLS & ECDSA.
	kineTLS, kinePurePQ, err := LoadClientTLSConfigForConfig(cfg)
	if err != nil {
		t.Fatalf("LoadClientTLSConfigForConfig(ML-DSA auto): %v", err)
	}
	if !kinePurePQ {
		t.Fatal("expected kine Pure-PQ auto-enabled for ML-DSA-65 HA certs")
	}
	kineCfg, err := BuildKineConfig(cfg, kineTLS)
	if err != nil {
		t.Fatalf("BuildKineConfig(ML-DSA auto): %v", err)
	}
	if !kineCfg.PurePQ || !kineCfg.RequirePQ {
		t.Fatalf("expected kineCfg PurePQ=true RequirePQ=true, got %+v", kineCfg)
	}
	kineStore := kine.NewStore(kineCfg)
	defer kineStore.Close()
	gotTLS := kineStore.TLSConfig()
	if gotTLS == nil || gotTLS.MinVersion != tls.VersionTLS13 ||
		len(gotTLS.CurvePreferences) != 1 || gotTLS.CurvePreferences[0] != tls.MLKEM1024 {
		t.Fatalf("expected Pure-PQ kine.Store TLSConfig [MLKEM1024], got %+v", gotTLS)
	}

	// Explicit DATASTORE_HA_PURE_PQ=true without TLS MUST fail closed with kine.ErrPQConfigRequired.
	noTLSCfg, err := LoadConfigFromEnv(func(k string) string {
		m := map[string]string{
			"DATASTORE_NODE_ID":        "ds-notls",
			"DATASTORE_ADVERTISE_ADDR": "127.0.0.1:9000",
			"DATASTORE_HA_PURE_PQ":     "true",
		}
		return m[k]
	})
	if err != nil {
		t.Fatalf("LoadConfigFromEnv(DATASTORE_HA_PURE_PQ=true, no TLS): %v", err)
	}
	if _, _, err := LoadClientTLSConfigForConfig(noTLSCfg); !errors.Is(err, kine.ErrPQConfigRequired) {
		t.Fatalf("LoadClientTLSConfigForConfig(DATASTORE_HA_PURE_PQ=true, no TLS) = %v, want kine.ErrPQConfigRequired", err)
	}
	if _, err := BuildKineConfig(noTLSCfg, nil); !errors.Is(err, kine.ErrPQConfigRequired) {
		t.Fatalf("BuildKineConfig(DATASTORE_HA_PURE_PQ=true, nil) = %v, want kine.ErrPQConfigRequired", err)
	}

	// Explicit DATASTORE_HA_PURE_PQ=true with ECDSA P-256 certs MUST fail closed.
	ecdsaHACfg, err := LoadConfigFromEnv(func(k string) string {
		m := map[string]string{
			"DATASTORE_NODE_ID":        "ds-ecdsa",
			"DATASTORE_ADVERTISE_ADDR": "127.0.0.1:9000",
			"DATASTORE_HA_PURE_PQ":     "true",
			"DATASTORE_HA_TLS_CA":      ecdsaCA,
			"DATASTORE_HA_TLS_CERT":    ecdsaCertPath,
			"DATASTORE_HA_TLS_KEY":     ecdsaKeyPath,
		}
		return m[k]
	})
	if err != nil {
		t.Fatalf("LoadConfigFromEnv(DATASTORE_HA_PURE_PQ=true, ECDSA): %v", err)
	}
	if _, _, err := LoadClientTLSConfigForConfig(ecdsaHACfg); !errors.Is(err, transport.ErrPurePQRequired) || !errors.Is(err, kine.ErrNonPQCertificate) {
		t.Fatalf("LoadClientTLSConfigForConfig(DATASTORE_HA_PURE_PQ=true, ECDSA) = %v, want ErrPurePQRequired+ErrNonPQCertificate", err)
	}
	if _, err := BuildKineConfig(ecdsaHACfg, ecdsaServerTLS); !errors.Is(err, transport.ErrPurePQRequired) || !errors.Is(err, kine.ErrNonPQCertificate) {
		t.Fatalf("BuildKineConfig(DATASTORE_HA_PURE_PQ=true, ECDSA) = %v, want ErrPurePQRequired+ErrNonPQCertificate", err)
	}
}
