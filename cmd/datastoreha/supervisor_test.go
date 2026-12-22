// Copyright 2025-2026 Hanzo AI Inc. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.

package main

import (
	"context"
	"crypto/tls"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/http/httptest"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"hanzo.ai/ha"
	"hanzo.ai/ha/adapters"
	"hanzo.ai/ha/kine"
	"hanzo.ai/ha/lease"
	"hanzo.ai/ha/quasarha"
)

// fakeDatastoreHTTP simulates Datastore's :8123 HTTP query API for system.replicas,
// hanzo_ha_fence DDL/DML, and writer settings profile readonly toggles.
type fakeDatastoreHTTP struct {
	mu             sync.Mutex
	replicasResp   string
	replicasStatus int
	fenceMax       map[string]uint64
	fenceRows      []string
	profileRO      *bool
	queries        []string
	srv            *httptest.Server
}

var insertEpochRE = regexp.MustCompile(`VALUES \('([^']+)',\s*(\d+),\s*'([^']+)'`)
var whereServiceRE = regexp.MustCompile(`WHERE service = '([^']+)'`)

func newFakeDatastoreHTTP(t *testing.T) *fakeDatastoreHTTP {
	t.Helper()
	f := &fakeDatastoreHTTP{
		replicasResp:   "0\t0\t0\n",
		replicasStatus: http.StatusOK,
		fenceMax:       make(map[string]uint64),
	}
	f.srv = httptest.NewServer(http.HandlerFunc(f.handle))
	t.Cleanup(f.srv.Close)
	return f
}

func (f *fakeDatastoreHTTP) URL() string { return f.srv.URL }

func (f *fakeDatastoreHTTP) setReplicas(resp string, status int) {
	f.mu.Lock()
	f.replicasResp = resp
	f.replicasStatus = status
	f.mu.Unlock()
}

func (f *fakeDatastoreHTTP) setPersistedFence(service string, epoch uint64) {
	f.mu.Lock()
	f.fenceMax[service] = epoch
	f.mu.Unlock()
}

func (f *fakeDatastoreHTTP) profileReadOnly() (bool, bool) {
	f.mu.Lock()
	defer f.mu.Unlock()
	if f.profileRO == nil {
		return false, false
	}
	return *f.profileRO, true
}

func (f *fakeDatastoreHTTP) handle(w http.ResponseWriter, r *http.Request) {
	body, err := io.ReadAll(r.Body)
	if err != nil {
		http.Error(w, err.Error(), http.StatusBadRequest)
		return
	}
	q := strings.TrimSpace(string(body))

	f.mu.Lock()
	defer f.mu.Unlock()
	f.queries = append(f.queries, q)

	switch {
	case strings.Contains(q, "FROM system.replicas"):
		w.WriteHeader(f.replicasStatus)
		_, _ = io.WriteString(w, f.replicasResp)

	case strings.HasPrefix(q, "CREATE DATABASE IF NOT EXISTS "),
		strings.HasPrefix(q, "CREATE TABLE IF NOT EXISTS "):
		w.WriteHeader(http.StatusOK)

	case strings.Contains(q, "SELECT max(epoch) FROM ") && strings.Contains(q, "hanzo_ha_fence"):
		m := whereServiceRE.FindStringSubmatch(q)
		var maxEp uint64
		if len(m) == 2 {
			maxEp = f.fenceMax[m[1]]
		}
		w.WriteHeader(http.StatusOK)
		_, _ = fmt.Fprintf(w, "%d\n", maxEp)

	case strings.Contains(q, "INSERT INTO ") && strings.Contains(q, "hanzo_ha_fence"):
		m := insertEpochRE.FindStringSubmatch(q)
		if len(m) != 4 {
			http.Error(w, "invalid fence insert: "+q, http.StatusBadRequest)
			return
		}
		ep, err := strconv.ParseUint(m[2], 10, 64)
		if err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		if ep > f.fenceMax[m[1]] {
			f.fenceMax[m[1]] = ep
		}
		f.fenceRows = append(f.fenceRows, fmt.Sprintf("%s:%d:%s", m[1], ep, m[3]))
		w.WriteHeader(http.StatusOK)

	case strings.Contains(q, "SETTINGS readonly = 1"):
		v := true
		f.profileRO = &v
		w.WriteHeader(http.StatusOK)

	case strings.Contains(q, "SETTINGS readonly = 0"):
		v := false
		f.profileRO = &v
		w.WriteHeader(http.StatusOK)

	default:
		http.Error(w, "unexpected query: "+q, http.StatusBadRequest)
	}
}

func testBaseConfig(nodeID, advertiseAddr, httpAddr string) Config {
	spec := DatastoreSpec()
	return Config{
		NodeID:        nodeID,
		AdvertiseAddr: advertiseAddr,
		HTTPAddr:      httpAddr,
		User:          "hanzo",
		FenceDB:       defaultFenceDB,
		WriterProfile: defaultWriterProfile,
		MaxLagSeconds: 5.0,
		AutoElect:     true,
		HAEndpoints:   []string{"127.0.0.1:2379"},
		LeaseKey:      spec.LeaseKey,
		LeaseTTL:      30 * time.Second,
		RenewInterval: 5 * time.Second,
	}
}

func TestDatastoreSupervisorReplicationLagGatePromotionFenceAndQuorumLoss(t *testing.T) {
	ctx := context.Background()
	fakeDS := newFakeDatastoreHTTP(t)
	store := lease.NewMemoryStore("quasar-1")

	var nowMu sync.Mutex
	now := time.Date(2026, 12, 17, 1, 0, 0, 0, time.UTC)
	clock := func() time.Time {
		nowMu.Lock()
		defer nowMu.Unlock()
		return now
	}

	cfg := testBaseConfig("ds-1", "10.0.0.11:9000", fakeDS.URL())
	hook, err := NewHTTPDatastoreFenceHook(HTTPFenceHookConfig{
		HTTPAddr:      cfg.HTTPAddr,
		ReplicaID:     cfg.NodeID,
		User:          cfg.User,
		FenceDB:       cfg.FenceDB,
		WriterProfile: cfg.WriterProfile,
	})
	if err != nil {
		t.Fatalf("NewHTTPDatastoreFenceHook: %v", err)
	}

	var demotes atomic.Int32
	sup, err := NewSupervisor(cfg, store, hook, SupervisorOptions{
		PQZAPEnabled: true,
		OnDemote:     func() { demotes.Add(1) },
		Now:          clock,
	})
	if err != nil {
		t.Fatalf("NewSupervisor: %v", err)
	}

	// 1. Replication lag > threshold (12.5s > 5.0s) MUST block promotion (ErrDatastoreReplicationLag).
	fakeDS.setReplicas("12.5\t42\t0\n", http.StatusOK)
	if err := sup.Step(ctx); !errors.Is(err, adapters.ErrDatastoreReplicationLag) {
		t.Fatalf("expected ErrDatastoreReplicationLag when lag=12.5s > 5s, got %v", err)
	}
	st := sup.Status()
	if st.WriteAuthorized || !hook.IsReadOnly() || st.Epoch != 0 {
		t.Fatalf("expected fenced standby during lag breach: status=%+v hookRO=%t", st, hook.IsReadOnly())
	}
	if st.ReplicationLagS != 12.5 || st.QueueSize != 42 {
		t.Fatalf("expected lag=12.5 queue=42, got lag=%v queue=%d", st.ReplicationLagS, st.QueueSize)
	}
	if rec, err := store.Get(ctx, cfg.LeaseKey); err != nil || rec.Exists {
		t.Fatalf("lagging replica must not acquire Quasar lease: rec=%+v err=%v", rec, err)
	}

	// /primary must return 503 while lagging.
	handler := sup.HealthHandler()
	rr := httptest.NewRecorder()
	handler.ServeHTTP(rr, httptest.NewRequest(http.MethodGet, "/primary", nil))
	if rr.Code != http.StatusServiceUnavailable {
		t.Fatalf("GET /primary while lagging = %d, want 503", rr.Code)
	}

	// 2. Caught-up replica (0.25s <= 5.0s) promotes, advances monotonic hanzo_ha_fence, enables writes.
	fakeDS.setReplicas("0.25\t1\t0\n", http.StatusOK)
	if err := sup.Step(ctx); err != nil {
		t.Fatalf("Step(caught-up): %v", err)
	}
	st = sup.Status()
	if st.Role != RolePrimary || !st.WriteAuthorized || st.Epoch != 1 || st.Leader != "ds-1" || !st.PQZAPEnabled {
		t.Fatalf("unexpected primary status: %+v", st)
	}
	if st.Domain != string(quasarha.DomainDataDatastore) || st.LeaseKey != "/hanzo/ha/datastore/writer" {
		t.Fatalf("unexpected domain/lease_key: %+v", st)
	}
	if hook.IsReadOnly() {
		t.Fatal("expected hook.IsReadOnly()==false after promotion")
	}
	if ro, ok := fakeDS.profileReadOnly(); !ok || ro {
		t.Fatalf("expected writer profile readonly=0 on Datastore, got ok=%t ro=%t", ok, ro)
	}

	// Verify /primary=200, /replica=503, /healthz=200 with expected JSON payload.
	rr = httptest.NewRecorder()
	handler.ServeHTTP(rr, httptest.NewRequest(http.MethodGet, "/primary", nil))
	if rr.Code != http.StatusOK {
		t.Fatalf("GET /primary while leader = %d, want 200", rr.Code)
	}
	rr = httptest.NewRecorder()
	handler.ServeHTTP(rr, httptest.NewRequest(http.MethodGet, "/replica", nil))
	if rr.Code != http.StatusServiceUnavailable {
		t.Fatalf("GET /replica while leader = %d, want 503", rr.Code)
	}
	rr = httptest.NewRecorder()
	handler.ServeHTTP(rr, httptest.NewRequest(http.MethodGet, "/healthz", nil))
	if rr.Code != http.StatusOK {
		t.Fatalf("GET /healthz while leader = %d, want 200", rr.Code)
	}
	var healthJSON Status
	if err := json.Unmarshal(rr.Body.Bytes(), &healthJSON); err != nil {
		t.Fatalf("decode /healthz JSON: %v", err)
	}
	if healthJSON.Node != "ds-1" || healthJSON.Role != RolePrimary || healthJSON.Epoch != 1 ||
		healthJSON.Leader != "ds-1" || healthJSON.ReplicationLagS != 0.25 || !healthJSON.PQZAPEnabled {
		t.Fatalf("unexpected /healthz JSON: %+v", healthJSON)
	}

	// 3. Monotonic epoch fence: advancing to epoch 2 succeeds; stale epoch 1 is REJECTED!
	if err := hook.AdvanceFence(ctx, cfg.LeaseKey, 2, "ds-1"); err != nil {
		t.Fatalf("AdvanceFence(2): %v", err)
	}
	if err := hook.AdvanceFence(ctx, cfg.LeaseKey, 1, "ds-old"); !errors.Is(err, ha.ErrStaleRound) {
		t.Fatalf("expected ha.ErrStaleRound for stale epoch 1, got %v", err)
	}

	// Fresh hook instance with zero in-memory state MUST still reject stale epoch against persisted max(epoch).
	freshHook, err := NewHTTPDatastoreFenceHook(HTTPFenceHookConfig{
		HTTPAddr:      cfg.HTTPAddr,
		ReplicaID:     "ds-stale",
		FenceDB:       cfg.FenceDB,
		WriterProfile: cfg.WriterProfile,
	})
	if err != nil {
		t.Fatalf("NewHTTPDatastoreFenceHook(fresh): %v", err)
	}
	if err := freshHook.AdvanceFence(ctx, cfg.LeaseKey, 1, "ds-stale"); !errors.Is(err, ha.ErrStaleRound) {
		t.Fatalf("expected fresh hook to reject stale epoch 1 against persisted max=2, got %v", err)
	}

	// 4. Quorum loss -> fail-closed demotion (readonly=true, WriteAuthorized=false, OnDemote called, /primary=503).
	store.SetAvailable(false)
	nowMu.Lock()
	now = now.Add(10 * time.Second)
	nowMu.Unlock()

	if err := sup.Step(ctx); !errors.Is(err, lease.ErrQuorumLost) {
		t.Fatalf("expected lease.ErrQuorumLost on quorum partition, got %v", err)
	}
	st = sup.Status()
	if st.Role != RoleDemoted || st.WriteAuthorized {
		t.Fatalf("expected RoleDemoted & WriteAuthorized=false on quorum loss: %+v", st)
	}
	if !hook.IsReadOnly() {
		t.Fatal("expected hook.IsReadOnly()==true on quorum loss")
	}
	if ro, ok := fakeDS.profileReadOnly(); !ok || !ro {
		t.Fatalf("expected Datastore writer profile readonly=1 on demotion, got ok=%t ro=%t", ok, ro)
	}
	if demotes.Load() != 1 {
		t.Fatalf("expected OnDemote callback count=1, got %d", demotes.Load())
	}

	rr = httptest.NewRecorder()
	handler.ServeHTTP(rr, httptest.NewRequest(http.MethodGet, "/primary", nil))
	if rr.Code != http.StatusServiceUnavailable {
		t.Fatalf("GET /primary after demotion = %d, want 503", rr.Code)
	}
	rr = httptest.NewRecorder()
	handler.ServeHTTP(rr, httptest.NewRequest(http.MethodGet, "/healthz", nil))
	if rr.Code != http.StatusServiceUnavailable {
		t.Fatalf("GET /healthz after demotion = %d, want 503", rr.Code)
	}
}

func TestDatastoreSupervisorFailoverAndNonReplicatedTable(t *testing.T) {
	ctx := context.Background()
	fake1 := newFakeDatastoreHTTP(t)
	fake2 := newFakeDatastoreHTTP(t)
	store := lease.NewMemoryStore("quasar-shared")

	// Simulate non-replicated / empty system.replicas on node 1, NULL aggregates on node 2.
	fake1.setReplicas("", http.StatusOK)
	fake2.setReplicas("\\N\t0\t\\N\n", http.StatusOK)

	var nowMu sync.Mutex
	now := time.Date(2026, 12, 17, 2, 0, 0, 0, time.UTC)
	clock := func() time.Time {
		nowMu.Lock()
		defer nowMu.Unlock()
		return now
	}

	peers := []ha.Member{
		{ID: "ds-1", Addr: "10.0.0.1:9000"},
		{ID: "ds-2", Addr: "10.0.0.2:9000"},
	}

	cfg1 := testBaseConfig("ds-1", "10.0.0.1:9000", fake1.URL())
	cfg1.Peers = peers
	hook1, _ := NewHTTPDatastoreFenceHook(HTTPFenceHookConfig{HTTPAddr: cfg1.HTTPAddr, ReplicaID: cfg1.NodeID, FenceDB: "default"})
	sup1, err := NewSupervisor(cfg1, store, hook1, SupervisorOptions{Now: clock})
	if err != nil {
		t.Fatalf("NewSupervisor(ds-1): %v", err)
	}

	cfg2 := testBaseConfig("ds-2", "10.0.0.2:9000", fake2.URL())
	cfg2.Peers = peers
	hook2, _ := NewHTTPDatastoreFenceHook(HTTPFenceHookConfig{HTTPAddr: cfg2.HTTPAddr, ReplicaID: cfg2.NodeID, FenceDB: "default"})
	sup2, err := NewSupervisor(cfg2, store, hook2, SupervisorOptions{Now: clock})
	if err != nil {
		t.Fatalf("NewSupervisor(ds-2): %v", err)
	}

	// Node 1 acquires epoch 1.
	if err := sup1.Step(ctx); err != nil {
		t.Fatalf("sup1.Step(1): %v", err)
	}
	if st1 := sup1.Status(); st1.Role != RolePrimary || !st1.WriteAuthorized || st1.Epoch != 1 {
		t.Fatalf("ds-1 expected primary at epoch 1: %+v", st1)
	}

	// Node 2 reconciles while ds-1 holds active lease -> becomes RoleReplica, /replica=200.
	if err := sup2.Step(ctx); err != nil {
		t.Fatalf("sup2.Step(standby): %v", err)
	}
	if st2 := sup2.Status(); st2.Role != RoleReplica || st2.WriteAuthorized || st2.Leader != "ds-1" {
		t.Fatalf("ds-2 expected replica following ds-1: %+v", st2)
	}
	rr := httptest.NewRecorder()
	sup2.HealthHandler().ServeHTTP(rr, httptest.NewRequest(http.MethodGet, "/replica", nil))
	if rr.Code != http.StatusOK {
		t.Fatalf("GET /replica on standby = %d, want 200", rr.Code)
	}

	// Expire ds-1 lease -> ds-2 takes over at monotonic epoch 2.
	nowMu.Lock()
	now = now.Add(cfg1.LeaseTTL + 5*time.Second)
	nowMu.Unlock()

	if err := sup2.Step(ctx); err != nil {
		t.Fatalf("sup2.Step(takeover): %v", err)
	}
	if st2 := sup2.Status(); st2.Role != RolePrimary || !st2.WriteAuthorized || st2.Epoch != 2 || st2.Leader != "ds-2" {
		t.Fatalf("ds-2 expected primary at epoch 2: %+v", st2)
	}

	// ds-1 steps again -> sees ds-2 as leader, demotes to read-only replica.
	if err := sup1.Step(ctx); err != nil {
		t.Fatalf("sup1.Step(post-takeover): %v", err)
	}
	if st1 := sup1.Status(); st1.Role != RoleReplica || st1.WriteAuthorized || st1.Leader != "ds-2" || !hook1.IsReadOnly() {
		t.Fatalf("ds-1 expected demoted replica following ds-2: st=%+v ro=%t", st1, hook1.IsReadOnly())
	}
}

func TestKinePQConfigFailClosedWithoutTLS(t *testing.T) {
	env := map[string]string{
		"DATASTORE_NODE_ID":        "ds-pq",
		"DATASTORE_ADVERTISE_ADDR": "10.0.0.10:9000",
		"DATASTORE_HA_REQUIRE_PQ":  "true",
	}
	cfg, err := LoadConfigFromEnv(func(k string) string { return env[k] })
	if err != nil {
		t.Fatalf("LoadConfigFromEnv: %v", err)
	}
	if !cfg.RequirePQ {
		t.Fatal("expected RequirePQ=true from DATASTORE_HA_REQUIRE_PQ=true")
	}
	if cfg.LeaseKey != "/hanzo/ha/datastore/writer" {
		t.Fatalf("LeaseKey = %q, want /hanzo/ha/datastore/writer", cfg.LeaseKey)
	}

	// BuildKineConfig MUST fail closed with kine.ErrPQConfigRequired when TLSConfig is nil.
	if _, err := BuildKineConfig(cfg, nil); !errors.Is(err, kine.ErrPQConfigRequired) {
		t.Fatalf("BuildKineConfig(RequirePQ=true, nil) = %v, want kine.ErrPQConfigRequired", err)
	}

	// Underlying kine.NewStore MUST also fail closed with kine.ErrPQConfigRequired on Get.
	rawStore := kine.NewStore(kine.Config{
		Endpoints: cfg.HAEndpoints,
		RequirePQ: true,
		TLSConfig: nil,
	})
	defer rawStore.Close()
	if _, err := rawStore.Get(context.Background(), cfg.LeaseKey); !errors.Is(err, kine.ErrPQConfigRequired) {
		t.Fatalf("kine.Store.Get(RequirePQ=true, nil TLS) = %v, want kine.ErrPQConfigRequired", err)
	}

	// Hybrid / empty PQTLSConfig without ML-DSA-65 identity & RootCAs MUST fail closed.
	if _, err := BuildKineConfig(cfg, kine.PQTLSConfig(nil)); err == nil {
		t.Fatal("BuildKineConfig(empty PQTLSConfig) must fail closed")
	}

	// With valid Pure-PQ ML-DSA-65 mTLS config, BuildKineConfig succeeds and pins MLKEM1024 only.
	pki := generateMLDSA65PKI(t)
	clientTLS, err := LoadClientTLSConfig(pki.caCertPath, pki.clientCertPath, pki.clientKeyPath, "localhost")
	if err != nil {
		t.Fatalf("LoadClientTLSConfig(ML-DSA-65): %v", err)
	}
	kcfg, err := BuildKineConfig(cfg, clientTLS)
	if err != nil {
		t.Fatalf("BuildKineConfig(with Pure-PQ TLS): %v", err)
	}
	if !kcfg.RequirePQ || !kcfg.PurePQ || kcfg.TLSConfig == nil ||
		len(kcfg.TLSConfig.CurvePreferences) != 1 || kcfg.TLSConfig.CurvePreferences[0] != tls.MLKEM1024 {
		t.Fatalf("expected strict Pure-PQ [MLKEM1024] kine config: %+v", kcfg)
	}
}

func TestAutoElectFalseStaysFencedReplica(t *testing.T) {
	ctx := context.Background()
	fakeDS := newFakeDatastoreHTTP(t)
	store := lease.NewMemoryStore("quasar-1")

	env := map[string]string{
		"DATASTORE_NODE_ID":             "ds-ro",
		"DATASTORE_ADVERTISE_ADDR":      "10.0.0.20:9000",
		"DATASTORE_HTTP_ADDR":           fakeDS.URL(),
		"HANZO_HA_DATASTORE_AUTO_ELECT": "false",
	}
	cfg, err := LoadConfigFromEnv(func(k string) string { return env[k] })
	if err != nil {
		t.Fatalf("LoadConfigFromEnv: %v", err)
	}
	if cfg.AutoElect {
		t.Fatal("expected AutoElect=false")
	}

	hook, err := NewHTTPDatastoreFenceHook(HTTPFenceHookConfig{
		HTTPAddr:      cfg.HTTPAddr,
		ReplicaID:     cfg.NodeID,
		FenceDB:       cfg.FenceDB,
		WriterProfile: cfg.WriterProfile,
	})
	if err != nil {
		t.Fatalf("NewHTTPDatastoreFenceHook: %v", err)
	}
	sup, err := NewSupervisor(cfg, store, hook, SupervisorOptions{})
	if err != nil {
		t.Fatalf("NewSupervisor: %v", err)
	}

	if err := sup.Step(ctx); err != nil {
		t.Fatalf("Step(AutoElect=false): %v", err)
	}
	st := sup.Status()
	if st.Role != RoleReplica || st.WriteAuthorized || !hook.IsReadOnly() {
		t.Fatalf("expected fenced replica with AutoElect=false: st=%+v ro=%t", st, hook.IsReadOnly())
	}
}

func TestSupervisorRunDemotesFailClosedOnShutdown(t *testing.T) {
	fakeDS := newFakeDatastoreHTTP(t)
	store := lease.NewMemoryStore("quasar-shutdown")
	cfg := testBaseConfig("ds-run", "10.0.0.30:9000", fakeDS.URL())
	cfg.RenewInterval = 20 * time.Millisecond
	cfg.LeaseTTL = 5 * time.Second

	hook, err := NewHTTPDatastoreFenceHook(HTTPFenceHookConfig{
		HTTPAddr:      cfg.HTTPAddr,
		ReplicaID:     cfg.NodeID,
		FenceDB:       cfg.FenceDB,
		WriterProfile: cfg.WriterProfile,
	})
	if err != nil {
		t.Fatalf("NewHTTPDatastoreFenceHook: %v", err)
	}
	var demotes atomic.Int32
	sup, err := NewSupervisor(cfg, store, hook, SupervisorOptions{
		OnDemote: func() { demotes.Add(1) },
	})
	if err != nil {
		t.Fatalf("NewSupervisor: %v", err)
	}

	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() {
		done <- sup.Run(ctx)
	}()

	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		if sup.Status().WriteAuthorized {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	if !sup.Status().WriteAuthorized {
		cancel()
		<-done
		t.Fatalf("supervisor did not promote during Run: %+v", sup.Status())
	}

	cancel()
	if err := <-done; err != nil {
		t.Fatalf("Run returned error: %v", err)
	}
	if st := sup.Status(); st.WriteAuthorized || st.Role != RoleDemoted || !hook.IsReadOnly() {
		t.Fatalf("expected fail-closed demotion on shutdown: st=%+v ro=%t", st, hook.IsReadOnly())
	}
	if demotes.Load() < 1 {
		t.Fatalf("expected OnDemote invoked on shutdown, got %d", demotes.Load())
	}
}
