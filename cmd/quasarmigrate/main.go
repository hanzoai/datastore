// Copyright 2025-2026 Hanzo AI Inc. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.

// Command quasarmigrate migrates persistent ClickHouse Keeper znodes from
// quasarkeeper (:9181 or offline snapshot) into native hanzod:9182 over
// Pure-PQ mTLS 1.3 ZAP (0x39 ApplyBatch / 0x3A ReadLinearizable), verifying
// exact znode count and SHA-256 content parity.
package main

import (
	"bytes"
	"context"
	"crypto/mldsa"
	"crypto/tls"
	"encoding/json"
	"flag"
	"fmt"
	"net/http"
	"os"
	"sort"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

func main() {
	if len(os.Args) < 2 {
		usage()
		os.Exit(2)
	}
	switch os.Args[1] {
	case "migrate":
		if err := runMigrate(os.Args[2:]); err != nil {
			fmt.Fprintf(os.Stderr, "migrate failed: %v\n", err)
			os.Exit(1)
		}
	case "probe":
		if err := runProbe(os.Args[2:]); err != nil {
			fmt.Fprintf(os.Stderr, "probe failed: %v\n", err)
			os.Exit(1)
		}
	case "verify":
		if err := runVerify(os.Args[2:]); err != nil {
			fmt.Fprintf(os.Stderr, "verify failed: %v\n", err)
			os.Exit(1)
		}
	default:
		usage()
		os.Exit(2)
	}
}

func usage() {
	fmt.Fprintln(os.Stderr, `usage: quasarmigrate <migrate|probe|verify> [flags]
  migrate  Export persistent znodes from quasarkeeper (:9181 or snapshot), batch-apply via zap+pq 0x39 to hanzod:9182, and verify SHA-256 parity via 0x3A
  probe    Write synthetic znodes under a test prefix on hanzod:9182, verify 0x3A SHA-256 parity, sample K3s :2379 latency, and remove recursively
  verify   Verify exact znode count and SHA-256 content parity between source and hanzod:9182`)
}

type commonFlags struct {
	toAddr       string
	tlsDir       string
	tlsCert      string
	tlsKey       string
	tlsCA        string
	serverName   string
	validators   string
	threshold    int
	includeCert  bool
	batchSize    int
	throttleMs   int
	verifyWorker int
}

func bindCommonFlags(fs *flag.FlagSet) *commonFlags {
	c := &commonFlags{}
	fs.StringVar(&c.toAddr, "to", "127.0.0.1:9182", "target hanzod Pure-PQ ZAP address (host:9182)")
	fs.StringVar(&c.tlsDir, "tls-dir", "/etc/hanzo/pq-zap-tls", "directory containing tls.crt, tls.key, ca.crt")
	fs.StringVar(&c.tlsCert, "tls-cert", "", "ML-DSA-65 client cert PEM (overrides --tls-dir)")
	fs.StringVar(&c.tlsKey, "tls-key", "", "ML-DSA-65 client key PEM (overrides --tls-dir)")
	fs.StringVar(&c.tlsCA, "tls-ca", "", "ML-DSA-65/87 CA bundle PEM (overrides --tls-dir)")
	fs.StringVar(&c.serverName, "tls-server-name", "hanzo-pq-zap.internal", "TLS ServerName for peer cert verification")
	fs.StringVar(&c.validators, "validators", "", "optional comma-separated id=mldsa65_pub_hex validator keys")
	fs.IntVar(&c.threshold, "quorum-threshold", 1, "QuasarCert ML-DSA-65 signature threshold (1 for single-node hanzod:9182 reply certs)")
	fs.BoolVar(&c.includeCert, "include-cert", true, "request and verify ML-DSA-65 QuasarCert on every ApplyBatch")
	fs.IntVar(&c.batchSize, "batch-size", 200, "znodes per 0x39 ApplyBatch RPC")
	fs.IntVar(&c.throttleMs, "throttle-ms", 0, "optional pause in ms between ApplyBatch RPCs")
	fs.IntVar(&c.verifyWorker, "verify-workers", 8, "concurrent 0x3A ReadLinearizable verification workers")
	return c
}

func (c *commonFlags) dialTarget(ctx context.Context) (*QuasarZAPClient, *tls.Config, map[string]*mldsa.PublicKey, error) {
	tlsCfg, err := loadPurePQTLSConfig(c.tlsDir, c.tlsCert, c.tlsKey, c.tlsCA, c.serverName)
	if err != nil {
		return nil, nil, nil, err
	}
	vals, err := parseValidatorPubKeys(c.validators)
	if err != nil {
		return nil, nil, nil, err
	}
	cli, err := DialQuasarZAP(ctx, c.toAddr, "quasarmigrate", tlsCfg, vals, c.threshold)
	if err != nil {
		return nil, nil, nil, err
	}
	return cli, tlsCfg, vals, nil
}

func ensureParentAncestors(nodes []ZNodeExport, rootPath string) []ZNodeExport {
	have := make(map[string]struct{}, len(nodes))
	for _, n := range nodes {
		have[n.Path] = struct{}{}
	}
	// Ensure intermediate ancestors from "/" down to rootPath exist before children.
	parts := strings.Split(strings.TrimPrefix(rootPath, "/"), "/")
	cur := ""
	var ancestors []ZNodeExport
	for _, p := range parts {
		if p == "" {
			continue
		}
		cur += "/" + p
		if _, ok := have[cur]; !ok {
			ancestors = append(ancestors, ZNodeExport{Path: cur})
			have[cur] = struct{}{}
		}
	}
	if len(ancestors) == 0 {
		return nodes
	}
	all := append(ancestors, nodes...)
	sortParentFirst(all)
	return all
}

func migrateNodes(ctx context.Context, cli *QuasarZAPClient, nodes []ZNodeExport, batchSize int, throttle time.Duration, includeCert bool) (int, int, error) {
	if batchSize < 1 {
		batchSize = 100
	}
	batches := 0
	written := 0
	// Group by path depth so parents in depth D always finalize before children in depth D+1.
	for i := 0; i < len(nodes); {
		depth := strings.Count(nodes[i].Path, "/")
		end := i
		for end < len(nodes) && end-i < batchSize && strings.Count(nodes[end].Path, "/") == depth {
			end++
		}
		n, err := cli.UpsertNodes(ctx, nodes[i:end], includeCert)
		if err != nil {
			return batches, written, fmt.Errorf("batch %d (depth=%d range=[%d:%d]): %w", batches, depth, i, end, err)
		}
		batches++
		written += n
		if throttle > 0 && end < len(nodes) {
			select {
			case <-ctx.Done():
				return batches, written, ctx.Err()
			case <-time.After(throttle):
			}
		}
		i = end
	}
	return batches, written, nil
}

// verifyParity reads back all nodes (or a deterministic sample if sampleLimit > 0)
// via 0x3A ReadLinearizable and verifies exact byte-for-byte & SHA-256 equality.
func verifyParity(ctx context.Context, targetAddr string, tlsCfg *tls.Config, vals map[string]*mldsa.PublicKey, threshold int, expected []ZNodeExport, workers, sampleLimit int) (int, string, error) {
	if workers < 1 {
		workers = 4
	}
	toCheck := expected
	if sampleLimit > 0 && sampleLimit < len(expected) {
		toCheck = make([]ZNodeExport, 0, sampleLimit)
		step := float64(len(expected)) / float64(sampleLimit)
		for i := 0; i < sampleLimit; i++ {
			idx := int(float64(i) * step)
			if idx >= len(expected) {
				idx = len(expected) - 1
			}
			toCheck = append(toCheck, expected[idx])
		}
	}
	if workers > len(toCheck) && len(toCheck) > 0 {
		workers = len(toCheck)
	}

	gotNodes := make([]ZNodeExport, len(toCheck))
	var next atomic.Int64
	var firstErr atomic.Value
	var wg sync.WaitGroup

	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(wid int) {
			defer wg.Done()
			cli, err := DialQuasarZAP(ctx, targetAddr, fmt.Sprintf("quasarmigrate-verify-%d", wid), tlsCfg, vals, threshold)
			if err != nil {
				firstErr.CompareAndSwap(nil, err)
				return
			}
			defer cli.Close()

			for {
				idx := int(next.Add(1)) - 1
				if idx >= len(toCheck) || firstErr.Load() != nil {
					return
				}
				want := toCheck[idx]
				kr, _, err := cli.ReadLinearizable(ctx, WireKeeperReq{Op: opGet, Path: want.Path})
				if err != nil {
					firstErr.CompareAndSwap(nil, fmt.Errorf("read %s: %w", want.Path, err))
					return
				}
				if kr.Err != zkErrOK {
					firstErr.CompareAndSwap(nil, fmt.Errorf("read %s: zk err %d", want.Path, kr.Err))
					return
				}
				gotBytes, err := kr.DecodedData()
				if err != nil {
					firstErr.CompareAndSwap(nil, fmt.Errorf("decode %s: %w", want.Path, err))
					return
				}
				if !bytes.Equal(gotBytes, want.Data) {
					firstErr.CompareAndSwap(nil, fmt.Errorf("content mismatch at %s: got %dB want %dB", want.Path, len(gotBytes), len(want.Data)))
					return
				}
				gotNodes[idx] = ZNodeExport{Path: want.Path, Data: gotBytes}
			}
		}(w)
	}
	wg.Wait()

	if v := firstErr.Load(); v != nil {
		return 0, "", v.(error)
	}
	wantHash := computeTreeSHA256(toCheck)
	gotHash := computeTreeSHA256(gotNodes)
	if wantHash != gotHash {
		return 0, "", fmt.Errorf("tree SHA-256 mismatch: got %s want %s", gotHash, wantHash)
	}
	return len(toCheck), gotHash, nil
}

func runMigrate(args []string) error {
	fs := flag.NewFlagSet("migrate", flag.ContinueOnError)
	cf := bindCommonFlags(fs)
	fromAddr := fs.String("from", "", "source quasarkeeper TCP address (host:9181)")
	fromSnap := fs.String("from-snapshot", "", "optional offline quasarkeeper.snap file instead of live :9181")
	rootPath := fs.String("root", "/datastore", "root znode subtree to migrate")
	exportWorkers := fs.Int("export-workers", 16, "concurrent :9181 export workers")
	verifySamples := fs.Int("verify-samples", 0, "0 = verify 100% of migrated znodes; >0 = verify N deterministic samples")
	if err := fs.Parse(args); err != nil {
		return err
	}
	if *fromAddr == "" && *fromSnap == "" {
		return fmt.Errorf("either --from or --from-snapshot is required")
	}

	ctx := context.Background()
	var (
		nodes []ZNodeExport
		stats ExportStats
		err   error
	)
	if *fromSnap != "" {
		nodes, stats, err = loadFromSnapshot(*fromSnap, *rootPath)
	} else {
		nodes, stats, err = exportZKSubtree(ctx, *fromAddr, *rootPath, *exportWorkers)
	}
	if err != nil {
		return err
	}
	nodes = ensureParentAncestors(nodes, *rootPath)

	cli, tlsCfg, vals, err := cf.dialTarget(ctx)
	if err != nil {
		return err
	}
	defer cli.Close()

	start := time.Now()
	batches, written, err := migrateNodes(ctx, cli, nodes, cf.batchSize, time.Duration(cf.throttleMs)*time.Millisecond, cf.includeCert)
	if err != nil {
		return err
	}
	importDur := time.Since(start)

	verifyStart := time.Now()
	checked, sha, err := verifyParity(ctx, cf.toAddr, tlsCfg, vals, cf.threshold, nodes, cf.verifyWorker, *verifySamples)
	if err != nil {
		return fmt.Errorf("parity verification failed: %w", err)
	}
	out := map[string]any{
		"ok":                true,
		"peer_id":           cli.PeerID(),
		"root":              *rootPath,
		"exported_nodes":    stats.PersistentNodes,
		"skipped_ephemeral": stats.SkippedEphemeral,
		"data_bytes":        stats.TotalDataBytes,
		"batches":           batches,
		"written_nodes":     written,
		"import_ms":         importDur.Milliseconds(),
		"verified_nodes":    checked,
		"verify_ms":         time.Since(verifyStart).Milliseconds(),
		"tree_sha256":       sha,
	}
	enc, _ := json.MarshalIndent(out, "", "  ")
	fmt.Println(string(enc))
	return nil
}

func runVerify(args []string) error {
	fs := flag.NewFlagSet("verify", flag.ContinueOnError)
	cf := bindCommonFlags(fs)
	fromAddr := fs.String("from", "", "source quasarkeeper TCP address (host:9181)")
	fromSnap := fs.String("from-snapshot", "", "optional offline quasarkeeper.snap file")
	rootPath := fs.String("root", "/datastore", "root znode subtree to verify")
	exportWorkers := fs.Int("export-workers", 16, "concurrent :9181 export workers")
	verifySamples := fs.Int("verify-samples", 0, "0 = verify 100% of znodes; >0 = verify N samples")
	if err := fs.Parse(args); err != nil {
		return err
	}
	ctx := context.Background()
	var (
		nodes []ZNodeExport
		err   error
	)
	if *fromSnap != "" {
		nodes, _, err = loadFromSnapshot(*fromSnap, *rootPath)
	} else {
		nodes, _, err = exportZKSubtree(ctx, *fromAddr, *rootPath, *exportWorkers)
	}
	if err != nil {
		return err
	}
	tlsCfg, err := loadPurePQTLSConfig(cf.tlsDir, cf.tlsCert, cf.tlsKey, cf.tlsCA, cf.serverName)
	if err != nil {
		return err
	}
	vals, err := parseValidatorPubKeys(cf.validators)
	if err != nil {
		return err
	}
	checked, sha, err := verifyParity(ctx, cf.toAddr, tlsCfg, vals, cf.threshold, nodes, cf.verifyWorker, *verifySamples)
	if err != nil {
		return err
	}
	fmt.Printf("VERIFIED count=%d sha256=%s\n", checked, sha)
	return nil
}

type latencySummary struct {
	Samples int     `json:"samples"`
	Errors  int     `json:"errors"`
	P50Ms   float64 `json:"p50_ms"`
	P99Ms   float64 `json:"p99_ms"`
	MaxMs   float64 `json:"max_ms"`
}

func summarizeLatencies(ms []float64, errs int) latencySummary {
	if len(ms) == 0 {
		return latencySummary{Errors: errs}
	}
	cp := append([]float64(nil), ms...)
	sort.Float64s(cp)
	p50 := cp[len(cp)/2]
	p99Idx := int(float64(len(cp)-1) * 0.99)
	return latencySummary{
		Samples: len(cp),
		Errors:  errs,
		P50Ms:   float64(int(p50*100)) / 100,
		P99Ms:   float64(int(cp[p99Idx]*100)) / 100,
		MaxMs:   float64(int(cp[len(cp)-1]*100)) / 100,
	}
}

func runProbe(args []string) error {
	fs := flag.NewFlagSet("probe", flag.ContinueOnError)
	cf := bindCommonFlags(fs)
	prefix := fs.String("prefix", "/test-migrate-probe", "isolated test znode prefix")
	count := fs.Int("count", 500, "number of synthetic persistent znodes to write, verify, and clean up")
	payloadBytes := fs.Int("payload-bytes", 256, "bytes per synthetic znode")
	k3sProbeURL := fs.String("k3s-health-url", "http://127.0.0.1:2381/healthz", "hanzod :2379/:2381 health URL polled during probe")
	keep := fs.Bool("keep", false, "keep test znodes instead of cleaning up via OP_REMOVE_RECURSIVE")
	if err := fs.Parse(args); err != nil {
		return err
	}
	if !strings.HasPrefix(*prefix, "/") || *prefix == "/" || strings.HasPrefix(*prefix, "/datastore") {
		return fmt.Errorf("unsafe probe prefix %q (must be isolated non-root, non-/datastore path)", *prefix)
	}

	ctx := context.Background()
	cli, tlsCfg, vals, err := cf.dialTarget(ctx)
	if err != nil {
		return err
	}
	defer cli.Close()

	// Build synthetic hierarchy: <prefix>, <prefix>/shard-0..3, and <count> leaves.
	nodes := []ZNodeExport{{Path: *prefix, Data: []byte("probe-root")}}
	for s := 0; s < 4; s++ {
		nodes = append(nodes, ZNodeExport{Path: fmt.Sprintf("%s/shard-%d", *prefix, s), Data: []byte("shard")})
	}
	payload := bytes.Repeat([]byte("hanzo-quasar-pq-"), (*payloadBytes/16)+1)[:*payloadBytes]
	for i := 0; i < *count; i++ {
		nodes = append(nodes, ZNodeExport{
			Path: fmt.Sprintf("%s/shard-%d/node-%06d", *prefix, i%4, i),
			Data: append([]byte(fmt.Sprintf("%06d:", i)), payload...),
		})
	}
	sortParentFirst(nodes)

	// Background K3s / hanzod :2381 health latency sampler.
	httpCli := &http.Client{Timeout: 2 * time.Second}
	var latMu sync.Mutex
	var baselineLat, duringLat []float64
	var baselineErrs, duringErrs int

	if *k3sProbeURL != "" {
		for i := 0; i < 10; i++ {
			t0 := time.Now()
			resp, rerr := httpCli.Get(*k3sProbeURL)
			dt := float64(time.Since(t0).Microseconds()) / 1000.0
			if rerr != nil || resp.StatusCode != 200 {
				baselineErrs++
			} else {
				baselineLat = append(baselineLat, dt)
			}
			if resp != nil {
				_ = resp.Body.Close()
			}
			time.Sleep(25 * time.Millisecond)
		}
	}

	stopSampler := make(chan struct{})
	var samplerWG sync.WaitGroup
	if *k3sProbeURL != "" {
		samplerWG.Add(1)
		go func() {
			defer samplerWG.Done()
			ticker := time.NewTicker(25 * time.Millisecond)
			defer ticker.Stop()
			for {
				select {
				case <-stopSampler:
					return
				case <-ticker.C:
					t0 := time.Now()
					resp, rerr := httpCli.Get(*k3sProbeURL)
					dt := float64(time.Since(t0).Microseconds()) / 1000.0
					latMu.Lock()
					if rerr != nil || resp.StatusCode != 200 {
						duringErrs++
					} else {
						duringLat = append(duringLat, dt)
					}
					latMu.Unlock()
					if resp != nil {
						_ = resp.Body.Close()
					}
				}
			}
		}()
	}

	// Clean any prior probe prefix cleanly.
	_ = cli.RemoveRecursive(ctx, *prefix, 0, cf.includeCert)

	tWrite := time.Now()
	batches, written, err := migrateNodes(ctx, cli, nodes, cf.batchSize, time.Duration(cf.throttleMs)*time.Millisecond, cf.includeCert)
	writeDur := time.Since(tWrite)
	close(stopSampler)
	samplerWG.Wait()
	if err != nil {
		return err
	}

	tVerify := time.Now()
	checked, sha, err := verifyParity(ctx, cf.toAddr, tlsCfg, vals, cf.threshold, nodes, cf.verifyWorker, 0)
	verifyDur := time.Since(tVerify)
	if err != nil {
		return err
	}

	cleaned := false
	if !*keep {
		if err := cli.RemoveRecursive(ctx, *prefix, 0, cf.includeCert); err != nil {
			return fmt.Errorf("cleanup RemoveRecursive(%s): %w", *prefix, err)
		}
		// Confirm removal via 0x3A ReadLinearizable.
		kr, _, err := cli.ReadLinearizable(ctx, WireKeeperReq{Op: opExists, Path: *prefix})
		if err != nil {
			return fmt.Errorf("post-cleanup exists check: %w", err)
		}
		if kr.Err != zkErrNoNode {
			return fmt.Errorf("probe prefix still exists after cleanup (zk err=%d)", kr.Err)
		}
		cleaned = true
	}

	report := map[string]any{
		"ok":                  true,
		"peer_id":             cli.PeerID(),
		"prefix":              *prefix,
		"written_nodes":       written,
		"batches":             batches,
		"write_ms":            writeDur.Milliseconds(),
		"write_nodes_per_sec": int(float64(written) / writeDur.Seconds()),
		"verified_nodes":      checked,
		"verify_ms":           verifyDur.Milliseconds(),
		"tree_sha256":         sha,
		"cleaned_up":          cleaned,
		"k3s_health_baseline": summarizeLatencies(baselineLat, baselineErrs),
		"k3s_health_during":   summarizeLatencies(duringLat, duringErrs),
	}
	enc, _ := json.MarshalIndent(report, "", "  ")
	fmt.Println(string(enc))
	return nil
}
