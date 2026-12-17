// Copyright 2025-2026 Hanzo AI Inc. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.

package main

import (
	"crypto/tls"
	"errors"
	"net"
	"testing"
	"time"
)

func TestDatastoreNativeSuite(t *testing.T) {
	pki := generateMLDSA65PKI(t)
	env := map[string]string{
		"HANZO_PQ_CRYPTO_SUITE":        "mlkem1024-mldsa65",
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
	for key, v := range map[string]string{
		"HANZO_PQ_CRYPTO_SUITE": "unknown", "HANZO_HA_ENDPOINTS": "http://localhost:2379",
		"DATASTORE_HA_TLS_SERVER_NAME": "", "DATASTORE_HA_TLS_CERT": "", "DATASTORE_HA_TLS_KEY": "", "DATASTORE_HA_TLS_CA": "",
		"DATASTORE_ZAP_TLS_CLIENT_CA": "", "DATASTORE_ZAP_TLS_CERT": "", "DATASTORE_ZAP_TLS_KEY": "",
		"DATASTORE_ZAP_BACKEND_ADDR": "192.0.2.1:9999", "DATASTORE_HA_REQUIRE_PQ": "false",
		"DATASTORE_HA_PURE_PQ": "false", "HANZO_HA_PURE_PQ": "off", "DATASTORE_ZAP_PURE_PQ": "0",
	} {
		old := env[key]
		env[key] = v
		if _, err := load(); !errors.Is(err, ErrInvalidConfig) {
			t.Errorf("unsafe %s returned %v", key, err)
		}
		env[key] = old
	}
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
	delete(env, "HANZO_PQ_CRYPTO_SUITE")
	delete(env, "DATASTORE_ZAP_TLS_CLIENT_CA")
	cfg, err = load()
	if err != nil {
		t.Fatal(err)
	}
	server, _, err = LoadServerTLSConfigForConfig(cfg)
	if err != nil || server.ClientAuth != tls.NoClientCert {
		t.Fatalf("standalone compatibility: %v", err)
	}
}
