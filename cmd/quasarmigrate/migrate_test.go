// Copyright 2025-2026 Hanzo AI Inc. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.

package main

import (
	"bytes"
	"context"
	"crypto/mldsa"
	"crypto/rand"
	"crypto/sha256"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"encoding/pem"
	"math/big"
	"net"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"testing"
	"time"
)

func generateTestPQPKI(t *testing.T, dir string) (*tls.Config, string, string, string) {
	t.Helper()
	caKey, err := mldsa.GenerateKey(mldsa.MLDSA65())
	if err != nil {
		t.Fatalf("gen CA ML-DSA-65: %v", err)
	}
	caTmpl := &x509.Certificate{
		SerialNumber:          big.NewInt(1),
		Subject:               pkix.Name{CommonName: "Test Pure-PQ ML-DSA-65 CA"},
		NotBefore:             time.Now().Add(-time.Hour),
		NotAfter:              time.Now().Add(24 * time.Hour),
		KeyUsage:              x509.KeyUsageCertSign | x509.KeyUsageCRLSign,
		BasicConstraintsValid: true,
		IsCA:                  true,
	}
	caDER, err := x509.CreateCertificate(rand.Reader, caTmpl, caTmpl, caKey.PublicKey(), caKey)
	if err != nil {
		t.Fatalf("create CA cert: %v", err)
	}
	caCert, err := x509.ParseCertificate(caDER)
	if err != nil {
		t.Fatalf("parse CA cert: %v", err)
	}

	leafKey, err := mldsa.GenerateKey(mldsa.MLDSA65())
	if err != nil {
		t.Fatalf("gen leaf ML-DSA-65: %v", err)
	}
	leafTmpl := &x509.Certificate{
		SerialNumber: big.NewInt(2),
		Subject:      pkix.Name{CommonName: "hanzo-pq-zap.internal"},
		DNSNames:     []string{"hanzo-pq-zap.internal", "localhost"},
		IPAddresses:  []net.IP{net.ParseIP("127.0.0.1")},
		NotBefore:    time.Now().Add(-time.Hour),
		NotAfter:     time.Now().Add(24 * time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth, x509.ExtKeyUsageClientAuth},
	}
	leafDER, err := x509.CreateCertificate(rand.Reader, leafTmpl, caCert, leafKey.PublicKey(), caKey)
	if err != nil {
		t.Fatalf("create leaf cert: %v", err)
	}
	leafKeyDER, err := x509.MarshalPKCS8PrivateKey(leafKey)
	if err != nil {
		t.Fatalf("marshal leaf key: %v", err)
	}

	caPath := filepath.Join(dir, "ca.crt")
	certPath := filepath.Join(dir, "tls.crt")
	keyPath := filepath.Join(dir, "tls.key")
	if err := os.WriteFile(caPath, pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: caDER}), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(certPath, pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: leafDER}), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(keyPath, pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: leafKeyDER}), 0o600); err != nil {
		t.Fatal(err)
	}

	pool := x509.NewCertPool()
	pool.AddCert(caCert)
	pair, err := tls.LoadX509KeyPair(certPath, keyPath)
	if err != nil {
		t.Fatal(err)
	}
	srvTLS := &tls.Config{
		Certificates:           []tls.Certificate{pair},
		ClientCAs:              pool,
		ClientAuth:             tls.RequireAndVerifyClientCert,
		MinVersion:             tls.VersionTLS13,
		MaxVersion:             tls.VersionTLS13,
		CurvePreferences:       []tls.CurveID{tls.MLKEM1024},
		SessionTicketsDisabled: true,
	}
	return srvTLS, certPath, keyPath, caPath
}

type mockQuasarServer struct {
	mu      sync.Mutex
	znodes  map[string][]byte
	height  uint64
	valKey  *mldsa.PrivateKey
	valID   string
	ln      net.Listener
	wg      sync.WaitGroup
}

func startMockQuasarServer(t *testing.T, srvTLS *tls.Config) (*mockQuasarServer, string) {
	t.Helper()
	valKey, err := mldsa.GenerateKey(mldsa.MLDSA65())
	if err != nil {
		t.Fatal(err)
	}
	ln, err := tls.Listen("tcp", "127.0.0.1:0", srvTLS)
	if err != nil {
		t.Fatal(err)
	}
	s := &mockQuasarServer{
		znodes: map[string][]byte{"/": nil},
		valKey: valKey,
		valID:  "mock-dgx",
		ln:     ln,
	}
	s.wg.Add(1)
	go func() {
		defer s.wg.Done()
		for {
			conn, err := ln.Accept()
			if err != nil {
				return
			}
			s.wg.Add(1)
			go func(c net.Conn) {
				defer s.wg.Done()
				defer c.Close()
				s.serveConn(c)
			}(conn)
		}
	}()
	return s, hex.EncodeToString(valKey.PublicKey().Bytes())
}

func (s *mockQuasarServer) close() {
	_ = s.ln.Close()
	s.wg.Wait()
}

func (s *mockQuasarServer) signCert(epoch, height uint64) *QuasarCert {
	digest := sha256.Sum256([]byte("mock-finality"))
	sig, err := s.valKey.Sign(rand.Reader, digest[:], &mldsa.Options{Context: quasarFIPSMldsaContext})
	if err != nil {
		panic(err)
	}
	return &QuasarCert{
		ChainID:        36963,
		Epoch:          epoch,
		Height:         height,
		FinalityDigest: digest[:],
		MLDSASigs:      map[string][]byte{s.valID: sig},
	}
}

func encodeMockApplyResp(resp *QuasarApplyResponse) []byte {
	dst := make([]byte, 0, 128)
	dst = binary.BigEndian.AppendUint64(dst, resp.ReqID)
	if resp.OK {
		dst = append(dst, 1)
	} else {
		dst = append(dst, 0)
	}
	dst = appendStringBE(dst, resp.Err)
	dst = binary.BigEndian.AppendUint64(dst, resp.Epoch)
	dst = binary.BigEndian.AppendUint64(dst, resp.Height)
	dst = append(dst, resp.StateHash[:]...)
	dst = binary.BigEndian.AppendUint32(dst, uint32(len(resp.Results)))
	for _, r := range resp.Results {
		dst = appendBytesBE(dst, r.Data)
		dst = appendStringBE(dst, r.Err)
	}
	if resp.Cert != nil {
		dst = append(dst, 1)
		dst = appendQuasarCert(dst, resp.Cert)
	} else {
		dst = append(dst, 0)
	}
	return dst
}

func encodeMockReadResp(resp *QuasarReadResponse) []byte {
	dst := make([]byte, 0, 64+len(resp.Data))
	if resp.OK {
		dst = append(dst, 1)
	} else {
		dst = append(dst, 0)
	}
	dst = appendStringBE(dst, resp.Err)
	dst = binary.BigEndian.AppendUint64(dst, resp.Epoch)
	dst = binary.BigEndian.AppendUint64(dst, resp.Height)
	dst = append(dst, resp.StateHash[:]...)
	dst = appendBytesBE(dst, resp.Data)
	return dst
}

func encodeMockAck(ok bool, h uint64, errStr string) []byte {
	var dst []byte
	if ok {
		dst = append(dst, 1)
	} else {
		dst = append(dst, 0)
	}
	dst = binary.BigEndian.AppendUint64(dst, h)
	dst = appendStringBE(dst, errStr)
	return dst
}

func (s *mockQuasarServer) serveConn(c net.Conn) {
	hs, err := readZAPStreamFrame(c)
	if err != nil {
		return
	}
	if _, ok := decodeZAPNodeIDHandshake(hs); !ok {
		return
	}
	if err := writeZAPStreamFrame(c, encodeZAPNodeIDHandshake(s.valID)); err != nil {
		return
	}
	for {
		frame, err := readZAPStreamFrame(c)
		if err != nil {
			return
		}
		corrID, _, inner, ok := unwrapZAPCorrelated(frame)
		if !ok {
			return
		}
		op, payload, ok := decodeZAPRaw(inner)
		if !ok {
			return
		}
		switch op {
		case zapOpClientApplyBatch:
			r := &binReaderBE{b: payload}
			reqID, _ := r.readU64()
			incCert, _ := r.readBool()
			cnt, _ := r.readU32()
			items := make([][]byte, cnt)
			for i := uint32(0); i < cnt; i++ {
				items[i], _ = r.readBytes()
			}
			_ = writeZAPStreamFrame(c, wrapZAPCorrelated(corrID, zapReqFlagResp, encodeZAPRaw(zapOpClientApplyBatch, encodeMockAck(true, s.height, ""))))

			s.mu.Lock()
			s.height++
			h := s.height
			results := make([]QuasarResult, 0, len(items))
			for _, raw := range items {
				var mut WireMutation
				_ = json.Unmarshal(raw, &mut)
				kr := WireKeeperResp{Zxid: int64(h), Err: zkErrOK}
				if mut.Request != nil {
					req := mut.Request
					kr.Op = req.Op
					switch req.Op {
					case opMulti:
						for _, sub := range req.SubRequests {
							rawData, _ := base64.StdEncoding.DecodeString(sub.Data)
							if _, exists := s.znodes[sub.Path]; !exists {
								s.znodes[sub.Path] = rawData
							}
							kr.SubResps = append(kr.SubResps, WireKeeperResp{Zxid: int64(h), Op: sub.Op, Err: zkErrOK, PathCreated: sub.Path})
						}
					case opCreateIfNotEx, opCreate:
						if _, exists := s.znodes[req.Path]; exists {
							if req.Op == opCreate {
								kr.Err = zkErrNodeExists
							} else {
								kr.PathCreated = req.Path
							}
						} else {
							rawData, _ := base64.StdEncoding.DecodeString(req.Data)
							s.znodes[req.Path] = rawData
							kr.PathCreated = req.Path
						}
					case opSet:
						rawData, _ := base64.StdEncoding.DecodeString(req.Data)
						s.znodes[req.Path] = rawData
					case opRemoveRecursive:
						pfx := req.Path + "/"
						for k := range s.znodes {
							if k == req.Path || strings.HasPrefix(k, pfx) {
								delete(s.znodes, k)
							}
						}
					}
				}
				b, _ := json.Marshal(kr)
				results = append(results, QuasarResult{Data: b})
			}
			var cert *QuasarCert
			if incCert {
				cert = s.signCert(1, h)
			}
			s.mu.Unlock()
			reply := &QuasarApplyResponse{
				ReqID:     reqID,
				OK:        true,
				Epoch:     1,
				Height:    h,
				StateHash: sha256.Sum256([]byte("state")),
				Results:   results,
				Cert:      cert,
			}
			_ = writeZAPStreamFrame(c, encodeZAPRaw(zapOpClientApplyReply, encodeMockApplyResp(reply)))

		case zapOpClientReadLinearizable:
			var req WireKeeperReq
			_ = json.Unmarshal(payload, &req)
			s.mu.Lock()
			h := s.height
			kr := WireKeeperResp{Zxid: int64(h), Op: req.Op, Err: zkErrOK}
			switch req.Op {
			case opGet:
				data, ok := s.znodes[req.Path]
				if !ok {
					kr.Err = zkErrNoNode
				} else {
					enc := base64.StdEncoding.EncodeToString(data)
					kr.Data = &enc
				}
			case opExists:
				if _, ok := s.znodes[req.Path]; !ok {
					kr.Err = zkErrNoNode
				}
			}
			s.mu.Unlock()
			kb, _ := json.Marshal(kr)
			rr := &QuasarReadResponse{
				OK:        true,
				Epoch:     1,
				Height:    h,
				StateHash: sha256.Sum256([]byte("state")),
				Data:      kb,
			}
			_ = writeZAPStreamFrame(c, wrapZAPCorrelated(corrID, zapReqFlagResp, encodeZAPRaw(zapOpClientReadLinearizable, encodeMockReadResp(rr))))
		}
	}
}

func TestPurePQMigrateVerifyAndCleanup(t *testing.T) {
	dir := t.TempDir()
	srvTLS, certPath, keyPath, caPath := generateTestPQPKI(t, dir)
	srv, valPubHex := startMockQuasarServer(t, srvTLS)
	defer srv.close()

	tlsCfg, err := loadPurePQTLSConfig("", certPath, keyPath, caPath, "hanzo-pq-zap.internal")
	if err != nil {
		t.Fatalf("loadPurePQTLSConfig: %v", err)
	}
	vals, err := parseValidatorPubKeys("mock-dgx=" + valPubHex)
	if err != nil {
		t.Fatalf("parseValidatorPubKeys: %v", err)
	}

	ctx := context.Background()
	cli, err := DialQuasarZAP(ctx, srv.ln.Addr().String(), "test-migrator", tlsCfg, vals, 1)
	if err != nil {
		t.Fatalf("DialQuasarZAP: %v", err)
	}
	defer cli.Close()
	if cli.PeerID() != "mock-dgx" {
		t.Fatalf("peerID=%q want mock-dgx", cli.PeerID())
	}

	nodes := []ZNodeExport{
		{Path: "/datastore", Data: []byte("root")},
		{Path: "/datastore/tables", Data: nil},
		{Path: "/datastore/tables/t1", Data: []byte("meta-1")},
		{Path: "/datastore/tables/t2", Data: []byte("meta-2")},
	}
	sortParentFirst(nodes)

	batches, written, err := migrateNodes(ctx, cli, nodes, 2, 0, true)
	if err != nil {
		t.Fatalf("migrateNodes: %v", err)
	}
	if written != len(nodes) || batches < 3 {
		t.Fatalf("written=%d batches=%d", written, batches)
	}

	// Idempotent second pass must succeed without error.
	if _, _, err := migrateNodes(ctx, cli, nodes, 2, 0, true); err != nil {
		t.Fatalf("idempotent migrateNodes: %v", err)
	}

	// Full SHA-256 parity check via 0x3A ReadLinearizable.
	checked, sha, err := verifyParity(ctx, srv.ln.Addr().String(), tlsCfg, vals, 1, nodes, 2, 0)
	if err != nil {
		t.Fatalf("verifyParity: %v", err)
	}
	if checked != len(nodes) || sha != computeTreeSHA256(nodes) {
		t.Fatalf("checked=%d sha=%s want=%s", checked, sha, computeTreeSHA256(nodes))
	}

	// RemoveRecursive cleanup check.
	if err := cli.RemoveRecursive(ctx, "/datastore", 0, true); err != nil {
		t.Fatalf("RemoveRecursive: %v", err)
	}
	kr, _, err := cli.ReadLinearizable(ctx, WireKeeperReq{Op: opExists, Path: "/datastore"})
	if err != nil || kr.Err != zkErrNoNode {
		t.Fatalf("expected ZNONODE after RemoveRecursive, got err=%v zk=%d", err, kr.Err)
	}
}

func TestQuasarCertRejectsWrongValidator(t *testing.T) {
	k1, _ := mldsa.GenerateKey(mldsa.MLDSA65())
	k2, _ := mldsa.GenerateKey(mldsa.MLDSA65())
	digest := sha256.Sum256([]byte("d"))
	sig, _ := k1.Sign(rand.Reader, digest[:], &mldsa.Options{Context: quasarFIPSMldsaContext})
	cert := &QuasarCert{
		Epoch:          1,
		Height:         10,
		FinalityDigest: digest[:],
		MLDSASigs:      map[string][]byte{"dgx": sig},
	}
	if err := verifyQuasarCert(cert, 1, 10, 1, map[string]*mldsa.PublicKey{"dgx": k1.PublicKey()}); err != nil {
		t.Fatalf("valid cert rejected: %v", err)
	}
	if err := verifyQuasarCert(cert, 1, 10, 1, map[string]*mldsa.PublicKey{"dgx": k2.PublicKey()}); err == nil {
		t.Fatal("expected tampered/wrong-key cert to fail closed")
	}
	if err := verifyQuasarCert(cert, 1, 10, 2, map[string]*mldsa.PublicKey{"dgx": k1.PublicKey()}); err == nil {
		t.Fatal("expected below-threshold cert to fail closed")
	}
}

func TestSnapshotLoaderSkipsEphemeralAndSortsParentFirst(t *testing.T) {
	dir := t.TempDir()
	snapPath := filepath.Join(dir, "quasarkeeper.snap")
	payload := `{"nodes":[
		{"path":"/datastore/a/b","data":"aGVsbG8="},
		{"path":"/datastore/a/is_active","data":"MQ==","ephemeral_owner":12345},
		{"path":"/datastore/a","data":"cm9vdA=="},
		{"path":"/other/skip","data":"eA=="}
	]}`
	if err := os.WriteFile(snapPath, []byte(payload), 0o644); err != nil {
		t.Fatal(err)
	}
	nodes, stats, err := loadFromSnapshot(snapPath, "/datastore")
	if err != nil {
		t.Fatalf("loadFromSnapshot: %v", err)
	}
	if stats.PersistentNodes != 2 || stats.SkippedEphemeral != 1 {
		t.Fatalf("unexpected stats: %+v", stats)
	}
	gotPaths := []string{nodes[0].Path, nodes[1].Path}
	if !bytes.Equal([]byte(strings.Join(gotPaths, ",")), []byte("/datastore/a,/datastore/a/b")) {
		t.Fatalf("wrong order: %v", gotPaths)
	}
	// Deterministic SHA-256 invariant regardless of input order.
	rev := []ZNodeExport{nodes[1], nodes[0]}
	sort.Slice(rev, func(i, j int) bool { return rev[i].Path > rev[j].Path })
	if computeTreeSHA256(nodes) != computeTreeSHA256(rev) {
		t.Fatal("tree SHA-256 must be order-independent")
	}
}
