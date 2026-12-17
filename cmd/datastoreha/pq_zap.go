// Copyright 2025-2026 Hanzo AI Inc. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.

package main

import (
	"context"
	"crypto/tls"
	"crypto/x509"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"net"
	"sync"
	"sync/atomic"
	"time"

	"zap-proto.io/go/transport"
)

const (
	defaultPQDialTimeout      = 5 * time.Second
	defaultPQHandshakeTimeout = 5 * time.Second
)

// PQZAPGatewayConfig configures the fail-closed Post-Quantum ZAP gateway.
// When PurePQ is true (or all configured server certificates are FIPS 204 ML-DSA),
// the gateway enforces 100% pure post-quantum TLS 1.3 (MLKEM1024 + ML-DSA).
type PQZAPGatewayConfig struct {
	ListenAddr       string
	BackendAddr      string
	TLSConfig        *tls.Config
	PurePQ           bool
	FenceWrites      bool
	WriteAuthorized  func() bool
	DialTimeout      time.Duration
	HandshakeTimeout time.Duration
	Logger           *slog.Logger
}

// PQZAPStats records runtime connection counters for observability and tests.
type PQZAPStats struct {
	AcceptedPQ     int64
	RejectedTLS    int64
	RejectedFenced int64
	Proxied        int64
}

// PQZAPGateway terminates strict Post-Quantum ZAP connections
// (Pure-PQ TLS 1.3 + MLKEM1024 + ML-DSA via zap-proto.io/go/transport.WrapPurePQListener,
// or MLKEM1024/X25519MLKEM768 via transport.WrapPQListener), verifies PQ TLS
// state on every connection, optionally enforces fail-closed write fencing
// against the Quasar HA supervisor, and proxies authorized traffic to the
// local loopback ZAP backend.
type PQZAPGateway struct {
	cfg              PQZAPGatewayConfig
	rawLn            net.Listener
	pqLn             net.Listener
	purePQ           bool
	clientAuth       tls.ClientAuthType
	dialTimeout      time.Duration
	handshakeTimeout time.Duration
	logger           *slog.Logger

	mu          sync.Mutex
	closed      bool
	activeConns map[net.Conn]struct{}
	wg          sync.WaitGroup

	acceptedPQ     atomic.Int64
	rejectedTLS    atomic.Int64
	rejectedFenced atomic.Int64
	proxied        atomic.Int64
}

func certChainIsMLDSA(cert *tls.Certificate) (bool, error) {
	if cert == nil {
		return false, fmt.Errorf("%w: nil certificate", transport.ErrPurePQRequired)
	}
	if len(cert.Certificate) > 0 {
		for i, der := range cert.Certificate {
			parsed, err := x509.ParseCertificate(der)
			if err != nil {
				return false, fmt.Errorf("%w: parse certificate[%d]: %v", transport.ErrPurePQRequired, i, err)
			}
			if !transport.IsPQCert(parsed) {
				return false, nil
			}
		}
		return true, nil
	}
	if cert.Leaf != nil {
		return transport.IsPQCert(cert.Leaf), nil
	}
	return false, fmt.Errorf("%w: empty certificate", transport.ErrPurePQRequired)
}

func isMLDSATLSConfig(cfg *tls.Config) bool {
	if cfg == nil || len(cfg.Certificates) == 0 {
		return false
	}
	for i := range cfg.Certificates {
		ok, err := certChainIsMLDSA(&cfg.Certificates[i])
		if err != nil || !ok {
			return false
		}
	}
	return true
}

func verifyPurePQStaticCerts(cfg *tls.Config) error {
	if cfg == nil {
		return nil
	}
	for i := range cfg.Certificates {
		ok, err := certChainIsMLDSA(&cfg.Certificates[i])
		if err != nil {
			return err
		}
		if !ok {
			return fmt.Errorf("%w: configured certificate[%d] is not FIPS 204 ML-DSA", transport.ErrPurePQRequired, i)
		}
	}
	return nil
}

func verifyGatewayTLSState(st *tls.ConnectionState, purePQ bool, clientAuth tls.ClientAuthType) error {
	if !purePQ {
		return transport.VerifyPQTLSState(st)
	}
	if clientAuth >= tls.RequireAnyClientCert || len(st.PeerCertificates) > 0 {
		return transport.VerifyPurePQTLSState(st)
	}
	if st.Version != tls.VersionTLS13 {
		return fmt.Errorf("%w: negotiated TLS version 0x%04x, want TLS 1.3", transport.ErrPurePQRequired, st.Version)
	}
	if st.CurveID != tls.MLKEM1024 {
		return fmt.Errorf("%w: negotiated curve %v, want MLKEM1024", transport.ErrPurePQRequired, st.CurveID)
	}
	return nil
}

// NewPQZAPGateway binds ListenAddr and wraps it with transport.WrapPurePQListener
// (when PurePQ is enabled or ML-DSA certs are configured) or transport.WrapPQListener.
func NewPQZAPGateway(cfg PQZAPGatewayConfig) (*PQZAPGateway, error) {
	if cfg.ListenAddr == "" {
		return nil, fmt.Errorf("%w: PQ ZAP ListenAddr is required", ErrInvalidConfig)
	}
	if cfg.BackendAddr == "" {
		return nil, fmt.Errorf("%w: PQ ZAP BackendAddr is required", ErrInvalidConfig)
	}
	if cfg.TLSConfig == nil ||
		(len(cfg.TLSConfig.Certificates) == 0 &&
			cfg.TLSConfig.GetCertificate == nil &&
			cfg.TLSConfig.GetConfigForClient == nil) {
		return nil, fmt.Errorf("%w: PQ ZAP requires server TLS certificate material (fail-closed)", ErrInvalidConfig)
	}
	if cfg.FenceWrites && cfg.WriteAuthorized == nil {
		return nil, fmt.Errorf("%w: PQ ZAP write fencing requires WriteAuthorized predicate (fail-closed)", ErrInvalidConfig)
	}

	dialTimeout := cfg.DialTimeout
	if dialTimeout <= 0 {
		dialTimeout = defaultPQDialTimeout
	}
	hsTimeout := cfg.HandshakeTimeout
	if hsTimeout <= 0 {
		hsTimeout = defaultPQHandshakeTimeout
	}
	logger := cfg.Logger
	if logger == nil {
		logger = slog.Default()
	}

	purePQ := cfg.PurePQ
	if !purePQ {
		if (len(cfg.TLSConfig.CurvePreferences) == 1 && cfg.TLSConfig.CurvePreferences[0] == tls.MLKEM1024) ||
			(len(cfg.TLSConfig.CurvePreferences) == 0 && isMLDSATLSConfig(cfg.TLSConfig)) {
			purePQ = true
		}
	}
	if purePQ {
		if err := verifyPurePQStaticCerts(cfg.TLSConfig); err != nil {
			return nil, fmt.Errorf("datastoreha/pqzap: %w", err)
		}
	}

	rawLn, err := net.Listen("tcp", cfg.ListenAddr)
	if err != nil {
		return nil, fmt.Errorf("listen PQ ZAP %s: %w", cfg.ListenAddr, err)
	}
	var pqLn net.Listener
	if purePQ {
		pqLn = transport.WrapPurePQListener(rawLn, cfg.TLSConfig)
	} else {
		pqLn = transport.WrapPQListener(rawLn, cfg.TLSConfig)
	}

	return &PQZAPGateway{
		cfg:              cfg,
		rawLn:            rawLn,
		pqLn:             pqLn,
		purePQ:           purePQ,
		clientAuth:       cfg.TLSConfig.ClientAuth,
		dialTimeout:      dialTimeout,
		handshakeTimeout: hsTimeout,
		logger:           logger,
		activeConns:      make(map[net.Conn]struct{}),
	}, nil
}

// PurePQ reports whether the gateway enforces 100% pure post-quantum TLS 1.3
// (MLKEM1024 + ML-DSA certificates).
func (g *PQZAPGateway) PurePQ() bool {
	return g.purePQ
}

// Addr returns the listener's bound network address.
func (g *PQZAPGateway) Addr() net.Addr {
	return g.pqLn.Addr()
}

// Stats returns a snapshot of gateway connection counters.
func (g *PQZAPGateway) Stats() PQZAPStats {
	return PQZAPStats{
		AcceptedPQ:     g.acceptedPQ.Load(),
		RejectedTLS:    g.rejectedTLS.Load(),
		RejectedFenced: g.rejectedFenced.Load(),
		Proxied:        g.proxied.Load(),
	}
}

// Serve accepts PQ TLS connections until ctx is canceled or Close is called.
func (g *PQZAPGateway) Serve(ctx context.Context) error {
	go func() {
		<-ctx.Done()
		_ = g.Close()
	}()

	for {
		conn, err := g.pqLn.Accept()
		if err != nil {
			if g.isClosed() || errors.Is(err, net.ErrClosed) || ctx.Err() != nil {
				g.wg.Wait()
				return nil
			}
			g.logger.Warn("PQ ZAP accept error", "err", err)
			continue
		}

		g.wg.Add(1)
		go func(c net.Conn) {
			defer g.wg.Done()
			g.handleConn(ctx, c)
		}(conn)
	}
}

// EvictFencedConns immediately terminates all active proxied connections when
// write fencing is enabled and the node loses write authority.
func (g *PQZAPGateway) EvictFencedConns() {
	if !g.cfg.FenceWrites {
		return
	}
	g.mu.Lock()
	conns := make([]net.Conn, 0, len(g.activeConns))
	for c := range g.activeConns {
		conns = append(conns, c)
	}
	g.mu.Unlock()
	for _, c := range conns {
		_ = c.Close()
	}
}

// Close shuts down the listener and closes all active connections.
func (g *PQZAPGateway) Close() error {
	g.mu.Lock()
	if g.closed {
		g.mu.Unlock()
		return nil
	}
	g.closed = true
	conns := make([]net.Conn, 0, len(g.activeConns))
	for c := range g.activeConns {
		conns = append(conns, c)
	}
	g.mu.Unlock()

	err := g.pqLn.Close()
	for _, c := range conns {
		_ = c.Close()
	}
	g.wg.Wait()
	return err
}

func (g *PQZAPGateway) isClosed() bool {
	g.mu.Lock()
	defer g.mu.Unlock()
	return g.closed
}

func (g *PQZAPGateway) trackConn(c net.Conn) bool {
	g.mu.Lock()
	defer g.mu.Unlock()
	if g.closed {
		return false
	}
	g.activeConns[c] = struct{}{}
	return true
}

func (g *PQZAPGateway) untrackConn(c net.Conn) {
	g.mu.Lock()
	delete(g.activeConns, c)
	g.mu.Unlock()
}

func (g *PQZAPGateway) handleConn(ctx context.Context, conn net.Conn) {
	defer conn.Close()

	tlsConn, ok := conn.(*tls.Conn)
	if !ok {
		g.rejectedTLS.Add(1)
		return
	}

	hsCtx, cancel := context.WithTimeout(ctx, g.handshakeTimeout)
	err := tlsConn.HandshakeContext(hsCtx)
	cancel()
	if err != nil {
		g.rejectedTLS.Add(1)
		g.logger.Debug("PQ ZAP handshake rejected", "remote", conn.RemoteAddr().String(), "err", err)
		return
	}

	st := tlsConn.ConnectionState()
	if err := verifyGatewayTLSState(&st, g.purePQ, g.clientAuth); err != nil {
		g.rejectedTLS.Add(1)
		g.logger.Warn("PQ ZAP state verification failed (fail-closed)", "remote", conn.RemoteAddr().String(), "pure_pq", g.purePQ, "err", err)
		return
	}
	g.acceptedPQ.Add(1)

	if g.cfg.FenceWrites && (g.cfg.WriteAuthorized == nil || !g.cfg.WriteAuthorized()) {
		g.rejectedFenced.Add(1)
		g.logger.Info("PQ ZAP connection refused: writer fenced (fail-closed)", "remote", conn.RemoteAddr().String())
		return
	}

	if !g.trackConn(tlsConn) {
		return
	}
	defer g.untrackConn(tlsConn)

	dialer := net.Dialer{Timeout: g.dialTimeout}
	backend, err := dialer.DialContext(ctx, "tcp", g.cfg.BackendAddr)
	if err != nil {
		g.logger.Warn("PQ ZAP backend dial failed", "backend", g.cfg.BackendAddr, "err", err)
		return
	}
	defer backend.Close()

	if !g.trackConn(backend) {
		return
	}
	defer g.untrackConn(backend)

	// Re-check write fencing right after dialing to close any race window.
	if g.cfg.FenceWrites && !g.cfg.WriteAuthorized() {
		g.rejectedFenced.Add(1)
		return
	}

	g.proxied.Add(1)
	proxyBidirectional(tlsConn, backend)
}

func proxyBidirectional(client, backend net.Conn) {
	var wg sync.WaitGroup
	wg.Add(2)

	copyHalf := func(dst, src net.Conn) {
		defer wg.Done()
		_, _ = io.Copy(dst, src)
		if cw, ok := dst.(interface{ CloseWrite() error }); ok {
			_ = cw.CloseWrite()
		}
	}

	go copyHalf(backend, client)
	go copyHalf(client, backend)
	wg.Wait()
}
