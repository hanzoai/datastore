// Copyright 2025-2026 Hanzo AI Inc. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.

package main

import (
	"context"
	"errors"
	"log/slog"
	"net/http"
	"os"
	"os/signal"
	"syscall"
	"time"

	"hanzo.ai/ha/kine"
)

func main() {
	logger := slog.New(slog.NewTextHandler(os.Stderr, &slog.HandlerOptions{Level: slog.LevelInfo}))

	cfg, err := LoadConfigFromEnv(os.Getenv)
	if err != nil {
		logger.Error("configuration error", "err", err)
		os.Exit(1)
	}

	kineTLS, _, err := LoadClientTLSConfigForConfig(cfg)
	if err != nil {
		logger.Error("failed to load Quasar HA client TLS config", "err", err)
		os.Exit(1)
	}
	kineCfg, err := BuildKineConfig(cfg, kineTLS)
	if err != nil {
		logger.Error("Quasar HA kine configuration rejected (fail-closed)", "err", err)
		os.Exit(1)
	}

	store := kine.NewStore(kineCfg)
	defer store.Close()

	hook, err := NewHTTPDatastoreFenceHook(HTTPFenceHookConfig{
		HTTPAddr:      cfg.HTTPAddr,
		ReplicaID:     cfg.NodeID,
		User:          cfg.User,
		Password:      cfg.Password,
		FenceDB:       cfg.FenceDB,
		WriterProfile: cfg.WriterProfile,
	})
	if err != nil {
		logger.Error("failed to initialize Datastore HTTP fence hook", "err", err)
		os.Exit(1)
	}

	pqZAPEnabled := cfg.ZAPPQListen != ""
	sup, err := NewSupervisor(cfg, store, hook, SupervisorOptions{
		PQZAPEnabled: pqZAPEnabled,
		Logger:       logger,
	})
	if err != nil {
		logger.Error("failed to initialize datastoreha supervisor", "err", err)
		os.Exit(1)
	}

	ctx, stop := signal.NotifyContext(context.Background(), syscall.SIGINT, syscall.SIGTERM)
	defer stop()

	var gw *PQZAPGateway
	var zapPurePQ bool
	if pqZAPEnabled {
		zapTLS, purePQ, err := LoadServerTLSConfigForConfig(cfg)
		if err != nil {
			logger.Error("failed to load PQ ZAP TLS config (fail-closed)", "err", err)
			os.Exit(1)
		}
		zapPurePQ = purePQ
		gw, err = NewPQZAPGateway(PQZAPGatewayConfig{
			ListenAddr:      cfg.ZAPPQListen,
			BackendAddr:     cfg.ZAPBackendAddr,
			TLSConfig:       zapTLS,
			PurePQ:          zapPurePQ,
			FenceWrites:     cfg.ZAPFenceWrites,
			WriteAuthorized: func() bool { return sup.Status().WriteAuthorized },
			Logger:          logger,
		})
		if err != nil {
			logger.Error("failed to start PQ ZAP gateway", "err", err)
			os.Exit(1)
		}
		sup.SetOnDemote(gw.EvictFencedConns)
		go func() {
			if err := gw.Serve(ctx); err != nil {
				logger.Error("PQ ZAP gateway exited with error", "err", err)
			}
		}()
		defer gw.Close()
	}

	if cfg.HealthAddr != "" {
		httpSrv := &http.Server{
			Addr:              cfg.HealthAddr,
			Handler:           sup.HealthHandler(),
			ReadHeaderTimeout: 5 * time.Second,
		}
		go func() {
			if err := httpSrv.ListenAndServe(); err != nil && !errors.Is(err, http.ErrServerClosed) {
				logger.Error("health HTTP server error", "err", err)
			}
		}()
		defer func() {
			shutCtx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
			defer cancel()
			_ = httpSrv.Shutdown(shutCtx)
		}()
	}

	spec := DatastoreSpec()
	logger.Info("starting hanzo-datastore-ha supervisor (unified Quasar HA + strict PQ ZAP)",
		"node", cfg.NodeID,
		"advertise", cfg.AdvertiseAddr,
		"datastore_http", cfg.HTTPAddr,
		"ha_endpoints", cfg.HAEndpoints,
		"lease_key", cfg.LeaseKey,
		"domain", spec.Domain,
		"auto_elect", cfg.AutoElect,
		"max_lag_s", cfg.MaxLagSeconds,
		"fence_db", cfg.FenceDB,
		"health_addr", cfg.HealthAddr,
		"pq_zap_listen", cfg.ZAPPQListen,
		"pq_zap_backend", cfg.ZAPBackendAddr,
		"pq_zap_pure_pq", zapPurePQ,
		"pq_zap_fence_writes", cfg.ZAPFenceWrites,
		"require_pq_ha", kineCfg.RequirePQ,
		"pure_pq_ha", kineCfg.PurePQ,
	)

	if err := sup.Run(ctx); err != nil {
		logger.Error("supervisor exited with error", "err", err)
		os.Exit(1)
	}
}
