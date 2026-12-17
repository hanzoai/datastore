// Copyright 2025-2026 Hanzo AI Inc. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.

package main

import (
	"crypto/mldsa"
	"crypto/tls"
	"crypto/x509"
	"fmt"
	"net"
	"net/netip"
	"strconv"
	"strings"
)

// applyFleetPQ applies the declared internal suite. Standalone installations
// without a selected suite retain the existing auto-detection behavior.
func (c *Config) applyFleetPQ(get func(string) string) error {
	switch get("HANZO_PQ_CRYPTO_SUITE") {
	case "":
		return nil
	case "mlkem1024-mldsa65":
	default:
		return fmt.Errorf("%w: unsupported HANZO_PQ_CRYPTO_SUITE", ErrInvalidConfig)
	}
	for _, key := range []string{"DATASTORE_HA_REQUIRE_PQ", "DATASTORE_HA_PURE_PQ", "HANZO_HA_PURE_PQ", "DATASTORE_ZAP_PURE_PQ"} {
		if raw := get(key); raw != "" {
			if flag, err := parseBool(raw); err != nil || !flag {
				return fmt.Errorf("%w: %s conflicts with native PQ", ErrInvalidConfig, key)
			}
		}
	}
	if c.TLSCAFile == "" || c.TLSCertFile == "" || c.TLSKeyFile == "" || c.TLSServerName == "" {
		return fmt.Errorf("%w: native HA requires DATASTORE_HA_TLS_CA, CERT, KEY and SERVER_NAME", ErrInvalidConfig)
	}
	for _, ep := range c.HAEndpoints {
		// Explicit insecure schemes can override client TLS in the etcd resolver.
		host, port, err := net.SplitHostPort(strings.TrimPrefix(ep, "https://"))
		p, e := strconv.ParseUint(port, 10, 16)
		if err != nil || e != nil || p == 0 || host == "" || strings.ContainsAny(host, "/@?#") {
			return fmt.Errorf("%w: native HA endpoints require host:port or HTTPS", ErrInvalidConfig)
		}
	}
	if c.ZAPPQListen != "" {
		if c.ZAPClientCA == "" || c.ZAPTLSCertFile == "" || c.ZAPTLSKeyFile == "" {
			return fmt.Errorf("%w: native ZAP requires DATASTORE_ZAP_TLS_CERT, KEY and CLIENT_CA", ErrInvalidConfig)
		}
		// The gateway terminates TLS. Keep the plaintext hop inside this host.
		addr, err := netip.ParseAddrPort(c.ZAPBackendAddr)
		if err != nil || !addr.Addr().IsLoopback() || addr.Port() == 0 {
			return fmt.Errorf("%w: native ZAP backend must be a loopback IP and port", ErrInvalidConfig)
		}
	}
	c.fleetPQ, c.RequirePQ = true, true
	c.PurePQ, c.purePQSet = true, true
	c.ZAPPurePQ, c.zapPurePQSet = true, true
	return nil
}

// Check subject key parameters independently from the issuer's signature.
func fleetCert(cert *x509.Certificate, ca bool) bool {
	if cert == nil || cert.IsCA != ca || (cert.SignatureAlgorithm != x509.MLDSA65 && cert.SignatureAlgorithm != x509.MLDSA87) {
		return false
	}
	pub, ok := cert.PublicKey.(*mldsa.PublicKey)
	return ok && pub != nil && (pub.Parameters() == mldsa.MLDSA65() || ca && pub.Parameters() == mldsa.MLDSA87())
}

func fleetTLS(base *tls.Config) (*tls.Config, error) {
	if base.InsecureSkipVerify || base.KeyLogWriter != nil || len(base.Certificates) == 0 || base.GetConfigForClient != nil || base.GetCertificate != nil || base.GetClientCertificate != nil || len(base.NameToCertificate) > 0 {
		return nil, fmt.Errorf("%w: native PQ requires verified TLS and static identities", ErrInvalidConfig)
	}
	for _, id := range base.Certificates {
		key, ok := id.PrivateKey.(*mldsa.PrivateKey)
		if !ok || key == nil || len(id.Certificate) == 0 {
			return nil, fmt.Errorf("%w: native identity missing", ErrInvalidConfig)
		}
		for i, der := range id.Certificate {
			cert, err := x509.ParseCertificate(der)
			if err != nil || !fleetCert(cert, i > 0) || (i == 0 && !key.PublicKey().Equal(cert.PublicKey)) {
				return nil, fmt.Errorf("%w: invalid native identity chain", ErrInvalidConfig)
			}
		}
	}
	out := base.Clone()
	out.MinVersion, out.MaxVersion = tls.VersionTLS13, tls.VersionTLS13
	out.CurvePreferences = []tls.CurveID{tls.MLKEM1024}
	out.SessionTicketsDisabled = true
	out.ClientSessionCache = nil
	previous := out.VerifyConnection
	out.VerifyConnection = func(st tls.ConnectionState) error {
		if st.Version != tls.VersionTLS13 || st.CurveID != tls.MLKEM1024 || st.DidResume || len(st.VerifiedChains) == 0 || len(st.PeerCertificates) == 0 {
			return fmt.Errorf("%w: fresh verified ML-KEM-1024 peer required", ErrInvalidConfig)
		}
		for i, cert := range st.PeerCertificates {
			if !fleetCert(cert, i > 0) {
				return fmt.Errorf("%w: invalid native peer identity", ErrInvalidConfig)
			}
		}
		for _, chain := range st.VerifiedChains {
			if len(chain) == 0 || chain[0] == nil || !chain[0].Equal(st.PeerCertificates[0]) {
				return fmt.Errorf("%w: missing verified leaf", ErrInvalidConfig)
			}
			for i, cert := range chain {
				if !fleetCert(cert, i > 0) {
					return fmt.Errorf("%w: invalid native peer chain", ErrInvalidConfig)
				}
			}
		}
		if previous != nil {
			return previous(st)
		}
		return nil
	}
	return out, nil
}
