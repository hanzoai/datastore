// Copyright 2025-2026 Hanzo AI Inc. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.

package main

import (
	"crypto/tls"
	"errors"
	"net"
	"os"
	"path/filepath"
	"testing"
	"time"
)

func TestDatastoreNativeSuite(t *testing.T) {
	pki := generateMLDSA65PKI(t)
	env := map[string]string{
		"DATASTORE_NODE_ID":            "ds",
		"DATASTORE_ADVERTISE_ADDR":     "127.0.0.1:9000",
		"DATASTORE_HA_TLS_SERVER_NAME": "localhost",
		"DATASTORE_HA_TLS_CERT":        pki.clientCertPath,
		"DATASTORE_HA_TLS_KEY":         pki.clientKeyPath,
		"DATASTORE_HA_TLS_CA":          pki.caCertPath,
		"DATASTORE_ZAP_TLS_CERT":       pki.serverCertPath,
		"DATASTORE_ZAP_TLS_KEY":        pki.serverKeyPath,
		"DATASTORE_ZAP_TLS_CLIENT_CA":  pki.caCertPath,
	}
	load := func() (Config, error) { return LoadConfigFromEnv(func(k string) string { return env[k] }) }

	// Non-loopback ZAP backend must still fail closed.
	env["DATASTORE_ZAP_BACKEND_ADDR"] = "192.0.2.1:9999"
	if _, err := load(); !errors.Is(err, ErrInvalidConfig) {
		t.Fatalf("unsafe DATASTORE_ZAP_BACKEND_ADDR returned %v", err)
	}
	delete(env, "DATASTORE_ZAP_BACKEND_ADDR")

	cfg, err := load()
	if err != nil {
		t.Fatal(err)
	}
	server, pure, err := LoadServerTLSConfigForConfig(cfg)
	if err != nil || !pure || server.ClientAuth != tls.RequireAndVerifyClientCert || server.ClientCAs == nil || !server.SessionTicketsDisabled {
		t.Fatalf("server: %v", err)
	}
	client, pure, err := LoadClientTLSConfigForConfig(cfg)
	if err != nil || !pure {
		t.Fatalf("client: %v", err)
	}
	for _, mutate := range []func(*tls.Config){
		func(c *tls.Config) { c.InsecureSkipVerify = true },
		func(c *tls.Config) { c.RootCAs = nil },
		func(c *tls.Config) { c.Certificates = nil },
		func(c *tls.Config) { c.ServerName = "other" },
	} {
		bad := client.Clone()
		mutate(bad)
		if _, err := BuildKineConfig(cfg, bad); err == nil {
			t.Fatal("unsafe Kine config accepted")
		}
	}
	store, err := BuildKineConfig(cfg, client)
	if err != nil || !store.RequirePQ || !store.PurePQ || !store.TLSConfig.SessionTicketsDisabled {
		t.Fatalf("Kine: %v", err)
	}
	a, b := net.Pipe()
	defer a.Close()
	defer b.Close()
	deadline := time.Now().Add(3 * time.Second)
	a.SetDeadline(deadline)
	b.SetDeadline(deadline)
	ch := make(chan error, 1)
	go func() { ch <- tls.Server(a, server).Handshake() }()
	conn := tls.Client(b, store.TLSConfig)
	if err := conn.Handshake(); err != nil {
		t.Fatal(err)
	}
	if err := <-ch; err != nil {
		t.Fatal(err)
	}
	st := conn.ConnectionState()
	if st.CurveID != tls.MLKEM1024 || len(st.LocalCertificate) == 0 {
		t.Fatal("missing pure mutual handshake")
	}
	st.VerifiedChains = nil
	if err := store.TLSConfig.VerifyConnection(st); err == nil {
		t.Fatal("unverified HA peer accepted")
	}
	// Missing client CA MUST still fail closed!
	delete(env, "DATASTORE_ZAP_TLS_CLIENT_CA")
	cfg, err = load()
	if err != nil {
		t.Fatal(err)
	}
	if _, _, err = LoadServerTLSConfigForConfig(cfg); !errors.Is(err, ErrInvalidConfig) {
		t.Fatalf("missing client CA must fail closed, got %v", err)
	}
	env["DATASTORE_ZAP_TLS_CLIENT_CA"] = pki.caCertPath
	// Legacy PQ-toggle env vars are ignored: Pure-PQ mTLS 1.3 remains unconditionally enabled.
	for _, flag := range []string{
		"HANZO_PQ_CRYPTO_SUITE",
		"DATASTORE_HA_REQUIRE_PQ",
		"DATASTORE_HA_PURE_PQ",
		"HANZO_HA_PURE_PQ",
		"DATASTORE_ZAP_PURE_PQ",
	} {
		env[flag] = "false"
		gotCfg, err := load()
		if err != nil {
			t.Fatalf("leftover %s=false must not crash startup: %v", flag, err)
		}
		if !gotCfg.RequirePQ || !gotCfg.PurePQ || !gotCfg.ZAPPurePQ {
			t.Fatalf("leftover %s=false weakened unconditional Pure-PQ config: %+v", flag, gotCfg)
		}
		delete(env, flag)
	}
}

func TestZeroConfigDefaultPQTLSDir(t *testing.T) {
	pki := generateMLDSA65PKI(t)
	dir := t.TempDir()
	copyFile := func(src, dst string) {
		t.Helper()
		b, err := os.ReadFile(src)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(dst, b, 0o600); err != nil {
			t.Fatal(err)
		}
	}
	copyFile(pki.caCertPath, filepath.Join(dir, "ca.crt"))
	copyFile(pki.serverCertPath, filepath.Join(dir, "tls.crt"))
	copyFile(pki.serverKeyPath, filepath.Join(dir, "tls.key"))

	env := map[string]string{
		"DATASTORE_NODE_ID":        "ds-0",
		"DATASTORE_ADVERTISE_ADDR": "127.0.0.1:9000",
		"HANZO_PQ_TLS_DIR":         dir,
	}
	cfg, err := LoadConfigFromEnv(func(k string) string { return env[k] })
	if err != nil {
		t.Fatalf("LoadConfigFromEnv(zero-config TLS dir): %v", err)
	}
	if cfg.TLSCAFile != filepath.Join(dir, "ca.crt") ||
		cfg.TLSCertFile != filepath.Join(dir, "tls.crt") ||
		cfg.TLSKeyFile != filepath.Join(dir, "tls.key") ||
		cfg.TLSServerName != defaultPQTLSServerName ||
		cfg.ZAPClientCA != filepath.Join(dir, "ca.crt") ||
		cfg.ZAPTLSCertFile != filepath.Join(dir, "tls.crt") ||
		cfg.ZAPTLSKeyFile != filepath.Join(dir, "tls.key") {
		t.Fatalf("unexpected auto-loaded TLS paths: %+v", cfg)
	}
	cli, pure, err := LoadClientTLSConfigForConfig(cfg)
	if err != nil || !pure {
		t.Fatalf("LoadClientTLSConfigForConfig(auto-loaded): pure=%v err=%v", pure, err)
	}
	if _, err := BuildKineConfig(cfg, cli); err != nil {
		t.Fatalf("BuildKineConfig(auto-loaded): %v", err)
	}
	if _, pure, err := LoadServerTLSConfigForConfig(cfg); err != nil || !pure {
		t.Fatalf("LoadServerTLSConfigForConfig(auto-loaded): pure=%v err=%v", pure, err)
	}
}
