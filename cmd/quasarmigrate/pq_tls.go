// Copyright 2025-2026 Hanzo AI Inc. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.

package main

import (
	"crypto/mldsa"
	"crypto/tls"
	"crypto/x509"
	"encoding/hex"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
)

const quasarFIPSMldsaContext = "Hanzo/HA/Quasar/v1"

func isFleetCert(cert *x509.Certificate, isCA bool) bool {
	if cert == nil || cert.IsCA != isCA {
		return false
	}
	if cert.SignatureAlgorithm != x509.MLDSA65 && cert.SignatureAlgorithm != x509.MLDSA87 {
		return false
	}
	pub, ok := cert.PublicKey.(*mldsa.PublicKey)
	if !ok || pub == nil {
		return false
	}
	return pub.Parameters() == mldsa.MLDSA65() || (isCA && pub.Parameters() == mldsa.MLDSA87())
}

// loadPurePQTLSConfig loads a fail-closed Pure-PQ mTLS 1.3 client config
// requiring MLKEM1024 key exchange and FIPS 204 ML-DSA-65 leaf / ML-DSA-65|87 CA.
func loadPurePQTLSConfig(tlsDir, certFile, keyFile, caFile, serverName string) (*tls.Config, error) {
	if tlsDir != "" {
		if certFile == "" {
			certFile = filepath.Join(tlsDir, "tls.crt")
		}
		if keyFile == "" {
			keyFile = filepath.Join(tlsDir, "tls.key")
		}
		if caFile == "" {
			caFile = filepath.Join(tlsDir, "ca.crt")
		}
	}
	if certFile == "" || keyFile == "" || caFile == "" {
		return nil, errors.New("pure-PQ mTLS requires cert, key, and ca files")
	}
	cert, err := tls.LoadX509KeyPair(certFile, keyFile)
	if err != nil {
		return nil, fmt.Errorf("load keypair: %w", err)
	}
	key, ok := cert.PrivateKey.(*mldsa.PrivateKey)
	if !ok || key == nil || len(cert.Certificate) == 0 {
		return nil, errors.New("pure-PQ mTLS requires an ML-DSA-65 private key")
	}
	for i, der := range cert.Certificate {
		parsed, perr := x509.ParseCertificate(der)
		if perr != nil || !isFleetCert(parsed, i > 0) || (i == 0 && !key.PublicKey().Equal(parsed.PublicKey)) {
			return nil, fmt.Errorf("invalid pure-PQ identity certificate[%d]", i)
		}
	}
	caPEM, err := os.ReadFile(caFile)
	if err != nil {
		return nil, fmt.Errorf("read CA bundle: %w", err)
	}
	pool := x509.NewCertPool()
	if !pool.AppendCertsFromPEM(caPEM) {
		return nil, fmt.Errorf("no valid CA certificates in %s", caFile)
	}
	if strings.TrimSpace(serverName) == "" {
		serverName = "hanzo-pq-zap.internal"
	}
	cfg := &tls.Config{
		ServerName:             serverName,
		Certificates:           []tls.Certificate{cert},
		RootCAs:                pool,
		MinVersion:             tls.VersionTLS13,
		MaxVersion:             tls.VersionTLS13,
		CurvePreferences:       []tls.CurveID{tls.MLKEM1024},
		SessionTicketsDisabled: true,
		ClientSessionCache:     nil,
		VerifyConnection: func(st tls.ConnectionState) error {
			if st.Version != tls.VersionTLS13 || st.CurveID != tls.MLKEM1024 || st.DidResume || len(st.VerifiedChains) == 0 || len(st.PeerCertificates) == 0 {
				return fmt.Errorf("peer did not negotiate fresh verified TLS 1.3 ML-KEM-1024 (ver=0x%x curve=%v)", st.Version, st.CurveID)
			}
			for i, pc := range st.PeerCertificates {
				if !isFleetCert(pc, i > 0) {
					return fmt.Errorf("peer certificate[%d] is not FIPS 204 ML-DSA-65/87", i)
				}
			}
			return nil
		},
	}
	return cfg, nil
}

// parseValidatorPubKeys parses "id=hex,id2=hex2" into ML-DSA-65 public keys.
func parseValidatorPubKeys(spec string) (map[string]*mldsa.PublicKey, error) {
	out := make(map[string]*mldsa.PublicKey)
	if strings.TrimSpace(spec) == "" {
		return out, nil
	}
	for _, entry := range strings.Split(spec, ",") {
		entry = strings.TrimSpace(entry)
		if entry == "" {
			continue
		}
		id, hexKey, ok := strings.Cut(entry, "=")
		if !ok {
			return nil, fmt.Errorf("invalid validator entry %q (want id=hex)", entry)
		}
		raw, err := hex.DecodeString(strings.TrimSpace(hexKey))
		if err != nil {
			return nil, fmt.Errorf("decode validator %q hex: %w", id, err)
		}
		pk, err := mldsa.NewPublicKey(mldsa.MLDSA65(), raw)
		if err != nil {
			return nil, fmt.Errorf("parse ML-DSA-65 public key for %q: %w", id, err)
		}
		out[strings.TrimSpace(id)] = pk
	}
	return out, nil
}

// verifyQuasarCert checks epoch/height binding and FIPS 204 ML-DSA-65 validator signatures.
func verifyQuasarCert(cert *QuasarCert, epoch, height uint64, threshold int, validators map[string]*mldsa.PublicKey) error {
	if cert == nil {
		return errors.New("QuasarCert missing")
	}
	if cert.Epoch != epoch {
		return fmt.Errorf("QuasarCert epoch mismatch: got %d want %d", cert.Epoch, epoch)
	}
	if cert.Height != height {
		return fmt.Errorf("QuasarCert height mismatch: got %d want %d", cert.Height, height)
	}
	if len(cert.FinalityDigest) == 0 {
		return errors.New("QuasarCert missing finality_digest")
	}
	if threshold < 1 {
		threshold = 1
	}
	if len(cert.MLDSASigs) < threshold {
		return fmt.Errorf("QuasarCert signer count %d < threshold %d", len(cert.MLDSASigs), threshold)
	}
	if len(validators) == 0 {
		return nil
	}
	verified := 0
	opts := &mldsa.Options{Context: quasarFIPSMldsaContext}
	for vid, sig := range cert.MLDSASigs {
		pk, ok := validators[vid]
		if !ok {
			return fmt.Errorf("QuasarCert signature from unknown validator %q", vid)
		}
		if err := mldsa.Verify(pk, cert.FinalityDigest, sig, opts); err != nil {
			return fmt.Errorf("QuasarCert ML-DSA-65 verify failed for %q: %w", vid, err)
		}
		verified++
	}
	if verified < threshold {
		return fmt.Errorf("QuasarCert verified signatures %d < threshold %d", verified, threshold)
	}
	return nil
}
