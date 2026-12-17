// Copyright 2025-2026 Hanzo AI Inc. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.

package main

import (
	"bytes"
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"encoding/pem"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"math"
	"net/http"
	"os"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"time"

	"hanzo.ai/ha"
	"hanzo.ai/ha/adapters"
	"hanzo.ai/ha/kine"
	"hanzo.ai/ha/lease"
	"hanzo.ai/ha/quasarha"
	"zap-proto.io/go/transport"
)

const (
	defaultHAEndpoints       = "127.0.0.1:2379"
	defaultDatastoreHTTPAddr = "http://127.0.0.1:8123"
	defaultFenceDB           = "system_ha"
	defaultWriterProfile     = "hanzo_ha_writer"
	defaultMaxLagSeconds     = 5.0
	defaultLeaseTTL          = 30 * time.Second
	defaultRenewInterval     = 5 * time.Second
	defaultHealthAddr        = ":8008"
	defaultZAPPQListen       = ":9996"
	defaultZAPBackendAddr    = "127.0.0.1:9999"
	defaultHTTPTimeout       = 5 * time.Second
)

var (
	// ErrInvalidConfig is returned when required configuration is missing or invalid.
	ErrInvalidConfig = errors.New("datastoreha: invalid configuration")
	identPattern     = regexp.MustCompile(`^[A-Za-z_][A-Za-z0-9_]*$`)
)

// Role represents the current HA role of the supervised Datastore node.
type Role string

const (
	RoleUnknown Role = "unknown"
	RolePrimary Role = "primary"
	RoleReplica Role = "replica"
	RoleDemoted Role = "demoted"
)

// Config holds canonical Hanzo Datastore Quasar HA & PQ ZAP configuration.
type Config struct {
	NodeID        string
	AdvertiseAddr string
	HTTPAddr      string
	User          string
	Password      string
	FenceDB       string
	WriterProfile string
	MaxLagSeconds float64
	AutoElect     bool

	HAEndpoints   []string
	Peers         []ha.Member
	LeaseKey      string
	LeaseTTL      time.Duration
	RenewInterval time.Duration
	fleetPQ       bool
	RequirePQ     bool
	PurePQ        bool
	purePQSet     bool
	TLSCAFile     string
	TLSCertFile   string
	TLSKeyFile    string
	TLSServerName string

	HealthAddr     string
	ZAPPQListen    string
	ZAPBackendAddr string
	ZAPTLSCertFile string
	ZAPTLSKeyFile  string
	ZAPClientCA    string
	ZAPPurePQ      bool
	zapPurePQSet   bool
	ZAPFenceWrites bool
}

// DatastoreSpec returns the canonical Hanzo Datastore data-plane specification
// from hanzo.ai/ha/adapters (DomainDataDatastore, /hanzo/ha/datastore/writer, :9996).
func DatastoreSpec() adapters.DataPlaneSpec {
	spec, ok := adapters.DataPlaneByName("datastore")
	if !ok {
		return adapters.DataPlaneSpec{
			Name:     "datastore",
			Domain:   quasarha.DomainDataDatastore,
			LeaseKey: "/hanzo/ha/datastore/writer",
			ZAPPort:  9996,
		}
	}
	return spec
}

// LoadConfigFromEnv parses and validates Config from environment variables.
func LoadConfigFromEnv(lookup func(string) string) (Config, error) {
	get := func(k string) string {
		if lookup == nil {
			return ""
		}
		return strings.TrimSpace(lookup(k))
	}

	spec := DatastoreSpec()
	healthAddr := get("DATASTORE_HA_HEALTH_ADDR")
	if healthAddr == "" {
		healthAddr = get("HANZO_HA_HEALTH_ADDR")
	}
	if healthAddr == "" {
		healthAddr = defaultHealthAddr
	}
	if isDisabledValue(healthAddr) {
		healthAddr = ""
	}

	zapListen := defaultIfEmpty(get("DATASTORE_ZAP_PQ_LISTEN"), defaultZAPPQListen)
	if isDisabledValue(zapListen) {
		zapListen = ""
	}

	writerProfile := defaultIfEmpty(get("DATASTORE_HA_WRITER_PROFILE"), defaultWriterProfile)
	if isDisabledValue(writerProfile) {
		writerProfile = ""
	}

	cfg := Config{
		NodeID:         get("DATASTORE_NODE_ID"),
		AdvertiseAddr:  get("DATASTORE_ADVERTISE_ADDR"),
		HTTPAddr:       defaultIfEmpty(get("DATASTORE_HTTP_ADDR"), defaultDatastoreHTTPAddr),
		User:           defaultIfEmpty(get("DATASTORE_USER"), "default"),
		Password:       get("DATASTORE_PASSWORD"),
		FenceDB:        defaultIfEmpty(get("DATASTORE_HA_FENCE_DB"), defaultFenceDB),
		WriterProfile:  writerProfile,
		MaxLagSeconds:  defaultMaxLagSeconds,
		AutoElect:      true,
		HAEndpoints:    splitCSV(defaultIfEmpty(get("HANZO_HA_ENDPOINTS"), defaultHAEndpoints)),
		LeaseKey:       defaultIfEmpty(get("HANZO_HA_LEASE_KEY"), spec.LeaseKey),
		LeaseTTL:       defaultLeaseTTL,
		RenewInterval:  defaultRenewInterval,
		RequirePQ:      false,
		TLSCAFile:      get("DATASTORE_HA_TLS_CA"),
		TLSCertFile:    get("DATASTORE_HA_TLS_CERT"),
		TLSKeyFile:     get("DATASTORE_HA_TLS_KEY"),
		TLSServerName:  get("DATASTORE_HA_TLS_SERVER_NAME"),
		HealthAddr:     healthAddr,
		ZAPPQListen:    zapListen,
		ZAPBackendAddr: defaultIfEmpty(get("DATASTORE_ZAP_BACKEND_ADDR"), defaultZAPBackendAddr),
		ZAPTLSCertFile: get("DATASTORE_ZAP_TLS_CERT"),
		ZAPTLSKeyFile:  get("DATASTORE_ZAP_TLS_KEY"),
		ZAPClientCA:    get("DATASTORE_ZAP_TLS_CLIENT_CA"),
		ZAPFenceWrites: true,
	}

	if raw := get("DATASTORE_HA_MAX_LAG_SECONDS"); raw != "" {
		v, err := strconv.ParseFloat(raw, 64)
		if err != nil || math.IsNaN(v) || math.IsInf(v, 0) || v < 0 {
			return Config{}, fmt.Errorf("%w: invalid DATASTORE_HA_MAX_LAG_SECONDS %q", ErrInvalidConfig, raw)
		}
		cfg.MaxLagSeconds = v
	}

	autoElectRaw := get("DATASTORE_HA_AUTO_ELECT")
	if autoElectRaw == "" {
		autoElectRaw = get("HANZO_HA_DATASTORE_AUTO_ELECT")
	}
	if autoElectRaw != "" {
		b, err := parseBool(autoElectRaw)
		if err != nil {
			return Config{}, fmt.Errorf("%w: invalid auto-elect flag %q", ErrInvalidConfig, autoElectRaw)
		}
		cfg.AutoElect = b
	}

	if raw := get("HANZO_HA_LEASE_TTL"); raw != "" {
		d, err := time.ParseDuration(raw)
		if err != nil || d <= 0 {
			return Config{}, fmt.Errorf("%w: invalid HANZO_HA_LEASE_TTL %q", ErrInvalidConfig, raw)
		}
		cfg.LeaseTTL = d
	}
	if raw := get("HANZO_HA_RENEW_INTERVAL"); raw != "" {
		d, err := time.ParseDuration(raw)
		if err != nil || d <= 0 {
			return Config{}, fmt.Errorf("%w: invalid HANZO_HA_RENEW_INTERVAL %q", ErrInvalidConfig, raw)
		}
		cfg.RenewInterval = d
	}
	if raw := get("DATASTORE_HA_REQUIRE_PQ"); raw != "" {
		b, err := parseBool(raw)
		if err != nil {
			return Config{}, fmt.Errorf("%w: invalid DATASTORE_HA_REQUIRE_PQ %q", ErrInvalidConfig, raw)
		}
		cfg.RequirePQ = b
	}
	rawHAPurePQ := get("DATASTORE_HA_PURE_PQ")
	if rawHAPurePQ == "" {
		rawHAPurePQ = get("HANZO_HA_PURE_PQ")
	}
	if rawHAPurePQ != "" {
		b, err := parseBool(rawHAPurePQ)
		if err != nil {
			return Config{}, fmt.Errorf("%w: invalid DATASTORE_HA_PURE_PQ %q", ErrInvalidConfig, rawHAPurePQ)
		}
		cfg.PurePQ = b
		cfg.purePQSet = true
	}
	if rawZAPPurePQ := get("DATASTORE_ZAP_PURE_PQ"); rawZAPPurePQ != "" {
		b, err := parseBool(rawZAPPurePQ)
		if err != nil {
			return Config{}, fmt.Errorf("%w: invalid DATASTORE_ZAP_PURE_PQ %q", ErrInvalidConfig, rawZAPPurePQ)
		}
		cfg.ZAPPurePQ = b
		cfg.zapPurePQSet = true
	}
	if raw := get("DATASTORE_ZAP_FENCE_WRITES"); raw != "" {
		b, err := parseBool(raw)
		if err != nil {
			return Config{}, fmt.Errorf("%w: invalid DATASTORE_ZAP_FENCE_WRITES %q", ErrInvalidConfig, raw)
		}
		cfg.ZAPFenceWrites = b
	}
	if raw := get("HANZO_HA_PEERS"); raw != "" {
		cfg.Peers = parsePeers(raw)
	}

	if err := cfg.applyFleetPQ(get); err != nil {
		return Config{}, err
	}
	if err := cfg.Validate(); err != nil {
		return Config{}, err
	}
	return cfg, nil
}

// Validate checks safety invariants on Config.
func (c Config) Validate() error {
	if strings.TrimSpace(c.NodeID) == "" {
		return fmt.Errorf("%w: DATASTORE_NODE_ID is required", ErrInvalidConfig)
	}
	if strings.TrimSpace(c.AdvertiseAddr) == "" {
		return fmt.Errorf("%w: DATASTORE_ADVERTISE_ADDR is required", ErrInvalidConfig)
	}
	if strings.TrimSpace(c.HTTPAddr) == "" {
		return fmt.Errorf("%w: DATASTORE_HTTP_ADDR is required", ErrInvalidConfig)
	}
	if !identPattern.MatchString(c.FenceDB) {
		return fmt.Errorf("%w: invalid DATASTORE_HA_FENCE_DB identifier %q", ErrInvalidConfig, c.FenceDB)
	}
	if c.WriterProfile != "" && !identPattern.MatchString(c.WriterProfile) {
		return fmt.Errorf("%w: invalid DATASTORE_HA_WRITER_PROFILE identifier %q", ErrInvalidConfig, c.WriterProfile)
	}
	if math.IsNaN(c.MaxLagSeconds) || math.IsInf(c.MaxLagSeconds, 0) || c.MaxLagSeconds < 0 {
		return fmt.Errorf("%w: invalid MaxLagSeconds %v", ErrInvalidConfig, c.MaxLagSeconds)
	}
	if len(c.HAEndpoints) == 0 {
		return fmt.Errorf("%w: HANZO_HA_ENDPOINTS must not be empty", ErrInvalidConfig)
	}
	if strings.TrimSpace(c.LeaseKey) == "" {
		return fmt.Errorf("%w: HANZO_HA_LEASE_KEY must not be empty", ErrInvalidConfig)
	}
	if c.LeaseTTL <= 0 {
		return fmt.Errorf("%w: HANZO_HA_LEASE_TTL must be positive", ErrInvalidConfig)
	}
	if c.RenewInterval <= 0 || c.RenewInterval >= c.LeaseTTL {
		return fmt.Errorf("%w: HANZO_HA_RENEW_INTERVAL (%s) must be > 0 and < HANZO_HA_LEASE_TTL (%s)",
			ErrInvalidConfig, c.RenewInterval, c.LeaseTTL)
	}
	return nil
}

// BuildKineConfig constructs a kine.Config for hanzod Quasar :2379 and enforces
// fail-closed PQ / Pure-PQ TLS whenever cfg.RequirePQ or PurePQ is enabled
// without a TLSConfig, or when PurePQ is requested with non-ML-DSA certificates.
func BuildKineConfig(cfg Config, tlsCfg *tls.Config) (kine.Config, error) {
	if cfg.fleetPQ {
		if !cfg.RequirePQ || !cfg.PurePQ || tlsCfg == nil || tlsCfg.RootCAs == nil || tlsCfg.ServerName == "" || tlsCfg.ServerName != cfg.TLSServerName {
			return kine.Config{}, fmt.Errorf("%w: native HA requires authenticated TLS", ErrInvalidConfig)
		}
		var err error
		tlsCfg, err = fleetTLS(tlsCfg)
		if err != nil {
			return kine.Config{}, err
		}
	}
	purePQ := cfg.PurePQ
	if !cfg.purePQSet && !purePQ && tlsCfg != nil {
		if (len(tlsCfg.CurvePreferences) == 1 && tlsCfg.CurvePreferences[0] == tls.MLKEM1024) ||
			(len(tlsCfg.CurvePreferences) == 0 && isMLDSATLSConfig(tlsCfg)) {
			purePQ = true
		}
	}
	if (cfg.RequirePQ || purePQ) && tlsCfg == nil {
		return kine.Config{}, kine.ErrPQConfigRequired
	}
	if purePQ {
		if err := verifyPurePQStaticCerts(tlsCfg); err != nil {
			return kine.Config{}, fmt.Errorf("%w: %w", err, kine.ErrNonPQCertificate)
		}
		tlsCfg = kine.PurePQTLSConfig(tlsCfg)
	}
	return kine.Config{
		Endpoints: cfg.HAEndpoints,
		TLSConfig: tlsCfg,
		RequirePQ: cfg.RequirePQ || purePQ,
		PurePQ:    purePQ,
	}, nil
}

func parseMLDSACAPEM(pemBytes []byte) (allMLDSA bool, count int, err error) {
	allMLDSA = true
	rest := pemBytes
	for {
		var block *pem.Block
		block, rest = pem.Decode(rest)
		if block == nil {
			break
		}
		if block.Type != "CERTIFICATE" {
			continue
		}
		parsed, err := x509.ParseCertificate(block.Bytes)
		if err != nil {
			return false, count, err
		}
		count++
		if !transport.IsPQCert(parsed) {
			allMLDSA = false
		}
	}
	if count == 0 {
		return false, 0, nil
	}
	return allMLDSA, count, nil
}

// LoadClientTLSConfig builds a PQ-pinned client *tls.Config for kine/Quasar gRPC.
// Automatically enables Pure-PQ (MLKEM1024 + ML-DSA) when loaded certs are ML-DSA.
// Returns (nil, nil) when no TLS file paths are configured.
func LoadClientTLSConfig(caFile, certFile, keyFile, serverName string) (*tls.Config, error) {
	tlsCfg, _, err := loadClientTLSConfig(caFile, certFile, keyFile, serverName, false, false)
	return tlsCfg, err
}

// LoadClientTLSConfigForConfig builds the kine/Quasar client TLS config honoring
// DATASTORE_HA_PURE_PQ / HANZO_HA_PURE_PQ or auto-enabling Pure-PQ for ML-DSA certs.
func LoadClientTLSConfigForConfig(cfg Config) (*tls.Config, bool, error) {
	return loadClientTLSConfig(cfg.TLSCAFile, cfg.TLSCertFile, cfg.TLSKeyFile, cfg.TLSServerName, cfg.PurePQ, cfg.purePQSet)
}

func loadClientTLSConfig(caFile, certFile, keyFile, serverName string, explicitPurePQ, purePQSet bool) (*tls.Config, bool, error) {
	if caFile == "" && certFile == "" && keyFile == "" {
		if (purePQSet && explicitPurePQ) || explicitPurePQ {
			return nil, true, kine.ErrPQConfigRequired
		}
		return nil, false, nil
	}
	base := &tls.Config{
		ServerName: serverName,
	}
	hasCertOrCA := false
	allMLDSA := true
	if caFile != "" {
		pemData, err := os.ReadFile(caFile)
		if err != nil {
			return nil, false, fmt.Errorf("read HA TLS CA %q: %w", caFile, err)
		}
		pool := x509.NewCertPool()
		if !pool.AppendCertsFromPEM(pemData) {
			return nil, false, fmt.Errorf("parse HA TLS CA %q: no valid PEM certificates", caFile)
		}
		caMLDSA, caCount, err := parseMLDSACAPEM(pemData)
		if err != nil || caCount == 0 {
			return nil, false, fmt.Errorf("parse HA TLS CA %q: %w", caFile, err)
		}
		hasCertOrCA = true
		if !caMLDSA {
			allMLDSA = false
		}
		base.RootCAs = pool
	}
	if certFile != "" || keyFile != "" {
		if certFile == "" || keyFile == "" {
			return nil, false, fmt.Errorf("%w: both DATASTORE_HA_TLS_CERT and DATASTORE_HA_TLS_KEY must be set", ErrInvalidConfig)
		}
		cert, err := tls.LoadX509KeyPair(certFile, keyFile)
		if err != nil {
			return nil, false, fmt.Errorf("load HA client key pair: %w", err)
		}
		certMLDSA, err := certChainIsMLDSA(&cert)
		if err != nil {
			return nil, false, fmt.Errorf("inspect HA client certificate: %w", err)
		}
		hasCertOrCA = true
		if !certMLDSA {
			allMLDSA = false
		}
		base.Certificates = []tls.Certificate{cert}
	}

	purePQ := hasCertOrCA && allMLDSA
	if purePQSet {
		purePQ = explicitPurePQ
	} else if explicitPurePQ {
		purePQ = true
	}
	if purePQ {
		if hasCertOrCA && !allMLDSA {
			return nil, false, fmt.Errorf("%w: %w: HA TLS configuration contains non-ML-DSA certificate", transport.ErrPurePQRequired, kine.ErrNonPQCertificate)
		}
		return kine.PurePQTLSConfig(base), true, nil
	}
	return kine.PQTLSConfig(base), false, nil
}

// LoadServerTLSConfig builds a PQ-pinned server *tls.Config for the ZAP gateway.
// Automatically enables Pure-PQ (MLKEM1024 + ML-DSA) when loaded certs are ML-DSA.
func LoadServerTLSConfig(certFile, keyFile, clientCAFile string) (*tls.Config, error) {
	tlsCfg, _, err := loadServerTLSConfig(certFile, keyFile, clientCAFile, false, false)
	return tlsCfg, err
}

// LoadServerTLSConfigForConfig builds the ZAP server TLS config honoring
// DATASTORE_ZAP_PURE_PQ or auto-enabling Pure-PQ when loaded certs are ML-DSA.
func LoadServerTLSConfigForConfig(cfg Config) (*tls.Config, bool, error) {
	c, pure, err := loadServerTLSConfig(cfg.ZAPTLSCertFile, cfg.ZAPTLSKeyFile, cfg.ZAPClientCA, cfg.ZAPPurePQ, cfg.zapPurePQSet)
	if err != nil || !cfg.fleetPQ {
		return c, pure, err
	}
	if !pure || c.ClientAuth != tls.RequireAndVerifyClientCert || c.ClientCAs == nil {
		return nil, false, fmt.Errorf("%w: native ZAP requires verified client certificates", ErrInvalidConfig)
	}
	c, err = fleetTLS(c)
	return c, true, err
}

func loadServerTLSConfig(certFile, keyFile, clientCAFile string, explicitPurePQ, purePQSet bool) (*tls.Config, bool, error) {
	if certFile == "" || keyFile == "" {
		return nil, false, fmt.Errorf("%w: DATASTORE_ZAP_TLS_CERT and DATASTORE_ZAP_TLS_KEY are required when PQ ZAP is enabled", ErrInvalidConfig)
	}
	cert, err := tls.LoadX509KeyPair(certFile, keyFile)
	if err != nil {
		return nil, false, fmt.Errorf("load ZAP server key pair: %w", err)
	}
	certMLDSA, err := certChainIsMLDSA(&cert)
	if err != nil {
		return nil, false, fmt.Errorf("inspect ZAP server certificate: %w", err)
	}
	base := &tls.Config{
		Certificates: []tls.Certificate{cert},
	}
	caMLDSA := true
	if clientCAFile != "" {
		pemData, err := os.ReadFile(clientCAFile)
		if err != nil {
			return nil, false, fmt.Errorf("read ZAP client CA %q: %w", clientCAFile, err)
		}
		pool := x509.NewCertPool()
		if !pool.AppendCertsFromPEM(pemData) {
			return nil, false, fmt.Errorf("parse ZAP client CA %q: no valid PEM certificates", clientCAFile)
		}
		var caCount int
		caMLDSA, caCount, err = parseMLDSACAPEM(pemData)
		if err != nil || caCount == 0 {
			return nil, false, fmt.Errorf("parse ZAP client CA %q: %w", clientCAFile, err)
		}
		base.ClientCAs = pool
		base.ClientAuth = tls.RequireAndVerifyClientCert
	}

	purePQ := certMLDSA && caMLDSA
	if purePQSet {
		purePQ = explicitPurePQ
	} else if explicitPurePQ {
		purePQ = true
	}
	if purePQ {
		if !certMLDSA {
			return nil, false, fmt.Errorf("%w: ZAP server certificate is not FIPS 204 ML-DSA", transport.ErrPurePQRequired)
		}
		if clientCAFile != "" && !caMLDSA {
			return nil, false, fmt.Errorf("%w: ZAP client CA contains non-ML-DSA certificate", transport.ErrPurePQRequired)
		}
		return transport.PurePQTLSConfig(base), true, nil
	}
	return transport.PQTLSConfig(base), false, nil
}

// ============================================================================
// HTTPDatastoreFenceHook (pure net/http over Datastore :8123)
// ============================================================================

// HTTPFenceHookConfig configures HTTPDatastoreFenceHook.
type HTTPFenceHookConfig struct {
	HTTPAddr      string
	ReplicaID     string
	User          string
	Password      string
	FenceDB       string
	WriterProfile string
	Client        *http.Client
}

// HTTPDatastoreFenceHook implements adapters.DatastoreFenceHook over Datastore's
// native HTTP interface (default 127.0.0.1:8123) using only net/http.
type HTTPDatastoreFenceHook struct {
	httpAddr      string
	replicaID     string
	user          string
	password      string
	fenceDB       string
	writerProfile string
	client        *http.Client

	mu        sync.Mutex
	readOnly  bool
	lastEpoch map[string]uint64
	lastOwner map[string]string
}

// NewHTTPDatastoreFenceHook creates a fail-closed DatastoreFenceHook (starts read-only).
func NewHTTPDatastoreFenceHook(cfg HTTPFenceHookConfig) (*HTTPDatastoreFenceHook, error) {
	addr := strings.TrimRight(strings.TrimSpace(cfg.HTTPAddr), "/")
	if addr == "" {
		return nil, fmt.Errorf("%w: HTTPAddr is required", ErrInvalidConfig)
	}
	fenceDB := defaultIfEmpty(strings.TrimSpace(cfg.FenceDB), defaultFenceDB)
	if !identPattern.MatchString(fenceDB) {
		return nil, fmt.Errorf("%w: invalid fence DB %q", ErrInvalidConfig, fenceDB)
	}
	profile := strings.TrimSpace(cfg.WriterProfile)
	if profile != "" && !identPattern.MatchString(profile) {
		return nil, fmt.Errorf("%w: invalid writer profile %q", ErrInvalidConfig, profile)
	}
	cli := cfg.Client
	if cli == nil {
		cli = &http.Client{Timeout: defaultHTTPTimeout}
	}
	return &HTTPDatastoreFenceHook{
		httpAddr:      addr,
		replicaID:     cfg.ReplicaID,
		user:          cfg.User,
		password:      cfg.Password,
		fenceDB:       fenceDB,
		writerProfile: profile,
		client:        cli,
		readOnly:      true, // fail-closed until promoted
		lastEpoch:     make(map[string]uint64),
		lastOwner:     make(map[string]string),
	}, nil
}

// IsReadOnly reports the local fail-closed read-only admission state.
func (h *HTTPDatastoreFenceHook) IsReadOnly() bool {
	h.mu.Lock()
	defer h.mu.Unlock()
	return h.readOnly
}

// ReplicationStatus queries system.replicas over Datastore HTTP API.
// Non-replicated instances (empty system.replicas or NULL aggregates) report
// LagSeconds=0, QueueSize=0, Healthy=true; replicated instances enforce actual
// max(absolute_delay) and sum(queue_size). Any HTTP/parse failure fails closed.
func (h *HTTPDatastoreFenceHook) ReplicationStatus(ctx context.Context) (adapters.DatastoreReplicationStatus, error) {
	const query = "SELECT max(absolute_delay), sum(queue_size), min(is_readonly) FROM system.replicas FORMAT TabSeparated"
	body, err := h.execSQL(ctx, query)
	if err != nil {
		return adapters.DatastoreReplicationStatus{
			ReplicaID: h.replicaID,
			Healthy:   false,
			ReadOnly:  true,
		}, err
	}

	line := strings.TrimSpace(body)
	if line == "" {
		return adapters.DatastoreReplicationStatus{
			ReplicaID:  h.replicaID,
			LagSeconds: 0,
			QueueSize:  0,
			Healthy:    true,
			ReadOnly:   h.IsReadOnly(),
		}, nil
	}
	if idx := strings.IndexByte(line, '\n'); idx >= 0 {
		line = strings.TrimSpace(line[:idx])
	}
	fields := strings.Split(line, "\t")
	if len(fields) != 3 {
		return adapters.DatastoreReplicationStatus{
			ReplicaID: h.replicaID,
			Healthy:   false,
			ReadOnly:  true,
		}, fmt.Errorf("datastoreha: unexpected system.replicas response %q", line)
	}

	lag, err := parseNullableFloat(fields[0])
	if err != nil || math.IsNaN(lag) || math.IsInf(lag, 0) || lag < 0 {
		return adapters.DatastoreReplicationStatus{
			ReplicaID: h.replicaID,
			Healthy:   false,
			ReadOnly:  true,
		}, fmt.Errorf("datastoreha: invalid absolute_delay %q: %v", fields[0], err)
	}
	queueSize, err := parseNullableInt64(fields[1])
	if err != nil || queueSize < 0 {
		return adapters.DatastoreReplicationStatus{
			ReplicaID: h.replicaID,
			Healthy:   false,
			ReadOnly:  true,
		}, fmt.Errorf("datastoreha: invalid queue_size %q: %v", fields[1], err)
	}
	minRO, err := parseNullableInt64(fields[2])
	if err != nil {
		return adapters.DatastoreReplicationStatus{
			ReplicaID: h.replicaID,
			Healthy:   false,
			ReadOnly:  true,
		}, fmt.Errorf("datastoreha: invalid is_readonly %q: %v", fields[2], err)
	}

	return adapters.DatastoreReplicationStatus{
		ReplicaID:  h.replicaID,
		LagSeconds: lag,
		QueueSize:  queueSize,
		Healthy:    true,
		ReadOnly:   minRO != 0 || h.IsReadOnly(),
	}, nil
}

// AdvanceFence creates the ReplacingMergeTree(epoch) hanzo_ha_fence table if
// needed, verifies strict epoch monotonicity against both persisted max(epoch)
// and local high-water state, and inserts the new (service, epoch, owner, updated_at) row.
func (h *HTTPDatastoreFenceHook) AdvanceFence(ctx context.Context, service string, epoch uint64, owner string) error {
	service = strings.TrimSpace(service)
	owner = strings.TrimSpace(owner)
	if service == "" || owner == "" || epoch == 0 {
		return fmt.Errorf("%w: service, owner, and positive epoch are required", ErrInvalidConfig)
	}

	h.mu.Lock()
	defer h.mu.Unlock()

	if prev := h.lastEpoch[service]; prev > epoch {
		return fmt.Errorf("%w: service %q epoch %d < local high-water %d", ha.ErrStaleRound, service, epoch, prev)
	} else if prev == epoch && h.lastOwner[service] != "" && h.lastOwner[service] != owner {
		return fmt.Errorf("%w: service %q epoch %d already owned by %q (rejected %q)",
			ha.ErrStaleRound, service, epoch, h.lastOwner[service], owner)
	}

	if h.fenceDB != "default" {
		if _, err := h.execSQL(ctx, fmt.Sprintf("CREATE DATABASE IF NOT EXISTS %s", h.fenceDB)); err != nil {
			return fmt.Errorf("create fence database %s: %w", h.fenceDB, err)
		}
	}

	createTableSQL := fmt.Sprintf(
		"CREATE TABLE IF NOT EXISTS %s.hanzo_ha_fence ("+
			"service String, "+
			"epoch UInt64, "+
			"owner String, "+
			"updated_at DateTime64(3, 'UTC')"+
			") ENGINE = ReplacingMergeTree(epoch) ORDER BY service",
		h.fenceDB,
	)
	if _, err := h.execSQL(ctx, createTableSQL); err != nil {
		return fmt.Errorf("create fence table %s.hanzo_ha_fence: %w", h.fenceDB, err)
	}

	escapedSvc := escapeSQLString(service)
	escapedOwner := escapeSQLString(owner)

	maxQuery := fmt.Sprintf(
		"SELECT max(epoch) FROM %s.hanzo_ha_fence WHERE service = '%s' FORMAT TabSeparated",
		h.fenceDB, escapedSvc,
	)
	rawMax, err := h.execSQL(ctx, maxQuery)
	if err != nil {
		return fmt.Errorf("query fence max(epoch) for %q: %w", service, err)
	}
	persistedMax, err := parseNullableUint64(strings.TrimSpace(rawMax))
	if err != nil {
		return fmt.Errorf("parse fence max(epoch) %q: %w", strings.TrimSpace(rawMax), err)
	}
	if persistedMax > epoch {
		h.lastEpoch[service] = persistedMax
		return fmt.Errorf("%w: service %q epoch %d < persisted max(epoch) %d",
			ha.ErrStaleRound, service, epoch, persistedMax)
	}

	insertSQL := fmt.Sprintf(
		"INSERT INTO %s.hanzo_ha_fence (service, epoch, owner, updated_at) VALUES ('%s', %d, '%s', now64(3))",
		h.fenceDB, escapedSvc, epoch, escapedOwner,
	)
	if _, err := h.execSQL(ctx, insertSQL); err != nil {
		return fmt.Errorf("insert fence row epoch %d for %q: %w", epoch, service, err)
	}

	h.lastEpoch[service] = epoch
	h.lastOwner[service] = owner
	return nil
}

// SetReadOnly enforces fail-closed writer fencing by toggling the Datastore
// writer settings profile and updating strict local admission state.
func (h *HTTPDatastoreFenceHook) SetReadOnly(ctx context.Context, readOnly bool) error {
	if readOnly {
		// Fail closed locally first so PQ ZAP and /primary refuse writes immediately.
		h.mu.Lock()
		h.readOnly = true
		h.mu.Unlock()
		if h.writerProfile != "" {
			q := fmt.Sprintf("ALTER SETTINGS PROFILE IF EXISTS %s SETTINGS readonly = 1", h.writerProfile)
			if _, err := h.execSQL(ctx, q); err != nil {
				return fmt.Errorf("set profile %s readonly=1: %w", h.writerProfile, err)
			}
		}
		return nil
	}

	if h.writerProfile != "" {
		q := fmt.Sprintf("ALTER SETTINGS PROFILE IF EXISTS %s SETTINGS readonly = 0", h.writerProfile)
		if _, err := h.execSQL(ctx, q); err != nil {
			h.mu.Lock()
			h.readOnly = true
			h.mu.Unlock()
			return fmt.Errorf("set profile %s readonly=0: %w", h.writerProfile, err)
		}
	}
	h.mu.Lock()
	h.readOnly = false
	h.mu.Unlock()
	return nil
}

func (h *HTTPDatastoreFenceHook) execSQL(ctx context.Context, query string) (string, error) {
	req, err := http.NewRequestWithContext(ctx, http.MethodPost, h.httpAddr+"/", bytes.NewBufferString(query))
	if err != nil {
		return "", err
	}
	req.Header.Set("Content-Type", "text/plain; charset=utf-8")
	if h.user != "" || h.password != "" {
		req.SetBasicAuth(h.user, h.password)
	}
	resp, err := h.client.Do(req)
	if err != nil {
		return "", err
	}
	defer resp.Body.Close()

	bodyBytes, err := io.ReadAll(io.LimitReader(resp.Body, 1<<20))
	if err != nil {
		return "", err
	}
	if resp.StatusCode != http.StatusOK {
		return "", fmt.Errorf("datastore HTTP %d: %s", resp.StatusCode, strings.TrimSpace(string(bodyBytes)))
	}
	return string(bodyBytes), nil
}

// ============================================================================
// Supervisor (Quasar HA Datastore Coordinator + Health Server)
// ============================================================================

// Status is a concurrency-safe snapshot returned by Supervisor.Status and /healthz.
type Status struct {
	Node            string  `json:"node"`
	AdvertiseAddr   string  `json:"advertise_addr,omitempty"`
	Role            Role    `json:"role"`
	WriteAuthorized bool    `json:"write_authorized"`
	Epoch           uint64  `json:"epoch"`
	Leader          string  `json:"leader,omitempty"`
	LeaderAddr      string  `json:"leader_addr,omitempty"`
	ReplicationLagS float64 `json:"replication_lag_s"`
	QueueSize       int64   `json:"queue_size"`
	Healthy         bool    `json:"healthy"`
	PQZAPEnabled    bool    `json:"pq_zap_enabled"`
	LeaseKey        string  `json:"lease_key"`
	Domain          string  `json:"domain"`
	LastError       string  `json:"last_error,omitempty"`
}

// SupervisorOptions configures optional collaborators for Supervisor.
type SupervisorOptions struct {
	Authority    *quasarha.Authority
	PQZAPEnabled bool
	OnDemote     func()
	Now          func() time.Time
	Logger       *slog.Logger
}

// Supervisor reconciles a local Hanzo Datastore node against unified Quasar HA
// via adapters.DatastoreCoordinator (replication-lag gate + monotonic epoch fence +
// fail-closed read-only demotion).
type Supervisor struct {
	cfg          Config
	spec         adapters.DataPlaneSpec
	store        lease.Store
	elector      *lease.Elector
	coord        *adapters.DatastoreCoordinator
	hook         adapters.DatastoreFenceHook
	pqZAPEnabled bool
	now          func() time.Time
	logger       *slog.Logger

	mu              sync.RWMutex
	onDemote        func()
	role            Role
	writeAuthorized bool
	epoch           uint64
	leader          string
	leaderAddr      string
	replicationLagS float64
	queueSize       int64
	healthy         bool
	lastErr         string
}

// NewSupervisor creates a validated Quasar HA Datastore supervisor.
func NewSupervisor(
	cfg Config,
	store lease.Store,
	hook adapters.DatastoreFenceHook,
	opts SupervisorOptions,
) (*Supervisor, error) {
	if err := cfg.Validate(); err != nil {
		return nil, err
	}
	if store == nil {
		return nil, fmt.Errorf("%w: lease store is required", ErrInvalidConfig)
	}
	if hook == nil {
		return nil, fmt.Errorf("%w: DatastoreFenceHook is required", ErrInvalidConfig)
	}

	spec := DatastoreSpec()
	if opts.Authority != nil && opts.Authority.Domain() != spec.Domain {
		return nil, fmt.Errorf("%w: datastore supervisor requires domain %q, got %q",
			quasarha.ErrCertInvalid, spec.Domain, opts.Authority.Domain())
	}

	nowFn := opts.Now
	if nowFn == nil {
		nowFn = time.Now
	}
	logger := opts.Logger
	if logger == nil {
		logger = slog.Default()
	}

	self := ha.Member{ID: cfg.NodeID, Addr: cfg.AdvertiseAddr}
	peers := append([]ha.Member(nil), cfg.Peers...)
	elector, err := lease.NewElector(lease.ElectorConfig{
		Store:         store,
		Key:           cfg.LeaseKey,
		Self:          self,
		Peers:         peers,
		LeaseTTL:      cfg.LeaseTTL,
		RenewInterval: cfg.RenewInterval,
		Authority:     opts.Authority,
		Now:           nowFn,
	})
	if err != nil {
		return nil, err
	}

	coord, err := adapters.NewDatastoreCoordinator(elector, opts.Authority)
	if err != nil {
		return nil, err
	}
	coord.WithFenceHook(hook)

	return &Supervisor{
		cfg:          cfg,
		spec:         spec,
		store:        store,
		elector:      elector,
		coord:        coord,
		hook:         hook,
		pqZAPEnabled: opts.PQZAPEnabled,
		onDemote:     opts.OnDemote,
		now:          nowFn,
		logger:       logger,
		role:         RoleUnknown,
	}, nil
}

// SetOnDemote registers a callback invoked whenever write authority is revoked.
func (s *Supervisor) SetOnDemote(fn func()) {
	s.mu.Lock()
	s.onDemote = fn
	s.mu.Unlock()
}

// Coordinator returns the underlying adapters.DatastoreCoordinator.
func (s *Supervisor) Coordinator() *adapters.DatastoreCoordinator {
	return s.coord
}

// Status returns a concurrency-safe snapshot of the supervisor state.
func (s *Supervisor) Status() Status {
	coordActive := s.coord.IsWriteAuthorized()
	coordEpoch := s.coord.CurrentEpoch()

	s.mu.RLock()
	defer s.mu.RUnlock()

	ep := s.epoch
	if coordEpoch > ep {
		ep = coordEpoch
	}
	return Status{
		Node:            s.cfg.NodeID,
		AdvertiseAddr:   s.cfg.AdvertiseAddr,
		Role:            s.role,
		WriteAuthorized: s.writeAuthorized && coordActive,
		Epoch:           ep,
		Leader:          s.leader,
		LeaderAddr:      s.leaderAddr,
		ReplicationLagS: s.replicationLagS,
		QueueSize:       s.queueSize,
		Healthy:         s.healthy,
		PQZAPEnabled:    s.pqZAPEnabled,
		LeaseKey:        s.cfg.LeaseKey,
		Domain:          string(s.spec.Domain),
		LastError:       s.lastErr,
	}
}

// Step performs one deterministic HA reconciliation cycle:
//  1. Probes local replication status for telemetry.
//  2. If AutoElect is disabled, stays fenced read-only as replica and tracks leader.
//  3. Otherwise invokes DatastoreCoordinator.PromoteWriter (replication-lag gate ->
//     Quasar lease acquisition/renewal -> monotonic hanzo_ha_fence -> SetReadOnly(false)).
//  4. On lag breach, lease loss, quorum loss, or fence error, fails closed
//     (SetReadOnly(true), WriteAuthorized=false) and fires OnDemote.
func (s *Supervisor) Step(ctx context.Context) error {
	if repStatus, repErr := s.hook.ReplicationStatus(ctx); repErr == nil {
		s.mu.Lock()
		s.replicationLagS = repStatus.LagSeconds
		s.queueSize = repStatus.QueueSize
		s.healthy = repStatus.Healthy
		s.mu.Unlock()
	} else {
		s.mu.Lock()
		s.healthy = false
		s.mu.Unlock()
	}

	if !s.cfg.AutoElect {
		_ = s.coord.DemoteWriter(ctx)
		leader, leaderAddr, ep := s.observeLeader(ctx)
		s.transitionDemoted(RoleReplica, leader, leaderAddr, ep, "")
		return nil
	}

	l, err := s.coord.PromoteWriter(ctx, s.cfg.MaxLagSeconds)
	if err == nil {
		s.mu.Lock()
		s.role = RolePrimary
		s.writeAuthorized = s.coord.IsWriteAuthorized()
		s.epoch = uint64(l.Round)
		s.leader = l.Owner.ID
		s.leaderAddr = l.Owner.Addr
		s.lastErr = ""
		s.mu.Unlock()
		return nil
	}

	switch {
	case errors.Is(err, adapters.ErrDatastoreReplicationLag):
		_ = s.coord.DemoteWriter(ctx)
		leader, leaderAddr, ep := s.observeLeader(ctx)
		nextRole := RoleReplica
		s.mu.RLock()
		if s.role == RolePrimary || s.writeAuthorized {
			nextRole = RoleDemoted
		}
		s.mu.RUnlock()
		s.transitionDemoted(nextRole, leader, leaderAddr, ep, err.Error())
		return err

	case errors.Is(err, lease.ErrNotLeaseHolder):
		leader, leaderAddr, ep := s.observeLeader(ctx)
		s.transitionDemoted(RoleReplica, leader, leaderAddr, ep, "")
		return nil

	default:
		// Quorum loss, stale epoch, or fence failure: fail closed as RoleDemoted.
		leader, leaderAddr, ep := s.observeLeader(ctx)
		s.transitionDemoted(RoleDemoted, leader, leaderAddr, ep, err.Error())
		return err
	}
}

// Run executes the supervisor reconciliation loop until ctx is canceled,
// then demotes fail-closed before returning.
func (s *Supervisor) Run(ctx context.Context) error {
	if err := s.Step(ctx); err != nil {
		s.logger.Warn("initial datastore HA reconcile failed (fail-closed)", "err", err)
	}

	ticker := time.NewTicker(s.cfg.RenewInterval)
	defer ticker.Stop()

	for {
		select {
		case <-ctx.Done():
			demoteCtx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
			if err := s.coord.DemoteWriter(demoteCtx); err != nil {
				s.logger.Warn("shutdown fail-closed demotion returned error", "err", err)
			}
			cancel()
			s.transitionDemoted(RoleDemoted, "", "", s.coord.CurrentEpoch(), "shutdown")
			return nil

		case <-ticker.C:
			if err := s.Step(ctx); err != nil {
				s.logger.Warn("datastore HA reconcile failed (fail-closed)", "err", err)
			}
		}
	}
}

func (s *Supervisor) observeLeader(ctx context.Context) (string, string, uint64) {
	rec, err := s.store.Get(ctx, s.cfg.LeaseKey)
	if err != nil || !rec.Exists {
		return "", "", s.coord.CurrentEpoch()
	}
	return rec.Lease.Node, rec.Lease.Addr, rec.Lease.Epoch
}

func (s *Supervisor) transitionDemoted(role Role, leader, leaderAddr string, epoch uint64, errMsg string) {
	s.mu.Lock()
	wasAuthorized := s.writeAuthorized
	s.role = role
	s.writeAuthorized = false
	if epoch > s.epoch {
		s.epoch = epoch
	}
	s.leader = leader
	s.leaderAddr = leaderAddr
	s.lastErr = errMsg
	cb := s.onDemote
	s.mu.Unlock()

	if wasAuthorized && cb != nil {
		cb()
	}
}

// HealthHandler returns an http.Handler serving /primary, /replica, and /healthz.
func (s *Supervisor) HealthHandler() http.Handler {
	mux := http.NewServeMux()
	mux.HandleFunc("/primary", func(w http.ResponseWriter, _ *http.Request) {
		st := s.Status()
		if st.Role == RolePrimary && st.WriteAuthorized {
			writeJSON(w, http.StatusOK, st)
			return
		}
		writeJSON(w, http.StatusServiceUnavailable, st)
	})
	mux.HandleFunc("/replica", func(w http.ResponseWriter, _ *http.Request) {
		st := s.Status()
		if st.Role == RoleReplica && !st.WriteAuthorized {
			writeJSON(w, http.StatusOK, st)
			return
		}
		writeJSON(w, http.StatusServiceUnavailable, st)
	})
	mux.HandleFunc("/healthz", func(w http.ResponseWriter, _ *http.Request) {
		st := s.Status()
		code := http.StatusServiceUnavailable
		if st.Role == RolePrimary || st.Role == RoleReplica {
			code = http.StatusOK
		}
		writeJSON(w, code, st)
	})
	return mux
}

func writeJSON(w http.ResponseWriter, status int, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(v)
}

// ============================================================================
// Helpers
// ============================================================================

func defaultIfEmpty(v, def string) string {
	if v == "" {
		return def
	}
	return v
}

func isDisabledValue(v string) bool {
	return strings.EqualFold(v, "off") || strings.EqualFold(v, "none") || strings.EqualFold(v, "false")
}

func splitCSV(raw string) []string {
	parts := strings.Split(raw, ",")
	out := make([]string, 0, len(parts))
	for _, p := range parts {
		p = strings.TrimSpace(p)
		if p != "" {
			out = append(out, p)
		}
	}
	return out
}

func parsePeers(raw string) []ha.Member {
	items := splitCSV(raw)
	out := make([]ha.Member, 0, len(items))
	for _, item := range items {
		id, addr, ok := strings.Cut(item, "=")
		id = strings.TrimSpace(id)
		addr = strings.TrimSpace(addr)
		if !ok {
			addr = id
		}
		if id != "" {
			out = append(out, ha.Member{ID: id, Addr: addr})
		}
	}
	return out
}

func parseBool(raw string) (bool, error) {
	switch strings.ToLower(strings.TrimSpace(raw)) {
	case "1", "t", "true", "yes", "on":
		return true, nil
	case "0", "f", "false", "no", "off":
		return false, nil
	default:
		return false, fmt.Errorf("invalid boolean %q", raw)
	}
}

func isNullToken(s string) bool {
	s = strings.TrimSpace(s)
	return s == "" || s == `\N` || strings.EqualFold(s, "null")
}

func parseNullableFloat(s string) (float64, error) {
	if isNullToken(s) {
		return 0, nil
	}
	return strconv.ParseFloat(strings.TrimSpace(s), 64)
}

func parseNullableInt64(s string) (int64, error) {
	if isNullToken(s) {
		return 0, nil
	}
	return strconv.ParseInt(strings.TrimSpace(s), 10, 64)
}

func parseNullableUint64(s string) (uint64, error) {
	if isNullToken(s) {
		return 0, nil
	}
	return strconv.ParseUint(strings.TrimSpace(s), 10, 64)
}

func escapeSQLString(s string) string {
	s = strings.ReplaceAll(s, `\`, `\\`)
	s = strings.ReplaceAll(s, `'`, `\'`)
	return s
}
