// Copyright 2025-2026 Hanzo AI Inc. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.

package main

import (
	"bytes"
	"compress/gzip"
	"context"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"net"
	"os"
	"sort"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

// ZNodeExport holds one persistent znode exported from quasarkeeper.
type ZNodeExport struct {
	Path string
	Data []byte
}

// ExportStats summarizes a ZooKeeper or offline snapshot export.
type ExportStats struct {
	PersistentNodes int
	SkippedEphemeral int
	TotalDataBytes  int64
	TreeSHA256      string
	Duration        time.Duration
}

// computeTreeSHA256 returns a deterministic SHA-256 digest over sorted (path, data) pairs.
func computeTreeSHA256(nodes []ZNodeExport) string {
	sorted := make([]ZNodeExport, len(nodes))
	copy(sorted, nodes)
	sort.Slice(sorted, func(i, j int) bool { return sorted[i].Path < sorted[j].Path })
	h := sha256.New()
	var lenBuf [8]byte
	for _, n := range sorted {
		binary.BigEndian.PutUint64(lenBuf[:], uint64(len(n.Path)))
		h.Write(lenBuf[:])
		h.Write([]byte(n.Path))
		binary.BigEndian.PutUint64(lenBuf[:], uint64(len(n.Data)))
		h.Write(lenBuf[:])
		h.Write(n.Data)
	}
	return hex.EncodeToString(h.Sum(nil))
}

// sortParentFirst orders nodes by path depth ascending, then lexicographically,
// ensuring every parent znode is created before any child.
func sortParentFirst(nodes []ZNodeExport) {
	sort.Slice(nodes, func(i, j int) bool {
		di := strings.Count(nodes[i].Path, "/")
		dj := strings.Count(nodes[j].Path, "/")
		if di != dj {
			return di < dj
		}
		return nodes[i].Path < nodes[j].Path
	})
}

// --- Offline quasarkeeper.snap loader ---

type snapFile struct {
	Nodes []struct {
		Path           string `json:"path"`
		Data           []byte `json:"data"`
		EphemeralOwner int64  `json:"ephemeral_owner"`
		Stat           struct {
			EphemeralOwner int64 `json:"ephemeral_owner"`
		} `json:"stat"`
	} `json:"nodes"`
}

func loadFromSnapshot(snapPath, rootPath string) ([]ZNodeExport, ExportStats, error) {
	start := time.Now()
	f, err := os.Open(snapPath)
	if err != nil {
		return nil, ExportStats{}, err
	}
	defer f.Close()
	var r io.Reader = f
	if strings.HasSuffix(snapPath, ".gz") || strings.HasSuffix(snapPath, ".snap") {
		gz, gerr := gzip.NewReader(f)
		if gerr == nil {
			defer gz.Close()
			r = gz
		} else {
			if _, serr := f.Seek(0, io.SeekStart); serr != nil {
				return nil, ExportStats{}, serr
			}
		}
	}
	var sf snapFile
	if err := json.NewDecoder(r).Decode(&sf); err != nil {
		return nil, ExportStats{}, fmt.Errorf("decode snapshot %s: %w", snapPath, err)
	}
	prefix := rootPath
	if prefix != "/" && !strings.HasSuffix(prefix, "/") {
		prefix += "/"
	}
	var nodes []ZNodeExport
	var stats ExportStats
	for _, n := range sf.Nodes {
		if rootPath != "/" && n.Path != rootPath && !strings.HasPrefix(n.Path, prefix) {
			continue
		}
		if n.EphemeralOwner != 0 || n.Stat.EphemeralOwner != 0 {
			stats.SkippedEphemeral++
			continue
		}
		nodes = append(nodes, ZNodeExport{Path: n.Path, Data: n.Data})
		stats.TotalDataBytes += int64(len(n.Data))
	}
	sortParentFirst(nodes)
	stats.PersistentNodes = len(nodes)
	stats.TreeSHA256 = computeTreeSHA256(nodes)
	stats.Duration = time.Since(start)
	return nodes, stats, nil
}

// --- Live ZooKeeper :9181 binary wire exporter (protocol v0, readOnly) ---

type zkConn struct {
	conn net.Conn
	xid  int32
}

func dialZK(addr string, timeout time.Duration) (*zkConn, error) {
	conn, err := net.DialTimeout("tcp", addr, timeout)
	if err != nil {
		return nil, err
	}
	if tc, ok := conn.(*net.TCPConn); ok {
		_ = tc.SetNoDelay(true)
	}
	_ = conn.SetDeadline(time.Now().Add(timeout))
	var b bytes.Buffer
	_ = binary.Write(&b, binary.BigEndian, int32(0))     // protoVersion
	_ = binary.Write(&b, binary.BigEndian, int64(0))     // lastZxidSeen
	_ = binary.Write(&b, binary.BigEndian, int32(30000)) // timeoutMs
	_ = binary.Write(&b, binary.BigEndian, int64(0))     // sessionId
	_ = binary.Write(&b, binary.BigEndian, int32(16))    // passwd len
	b.Write(make([]byte, 16))
	b.WriteByte(1) // readOnly = true
	if err := writeZKFrame(conn, b.Bytes()); err != nil {
		_ = conn.Close()
		return nil, err
	}
	resp, err := readZKFrame(conn)
	if err != nil {
		_ = conn.Close()
		return nil, err
	}
	if len(resp) < 4 {
		_ = conn.Close()
		return nil, fmt.Errorf("short zk handshake response (%d bytes)", len(resp))
	}
	_ = conn.SetDeadline(time.Time{})
	return &zkConn{conn: conn}, nil
}

func writeZKFrame(w io.Writer, body []byte) error {
	var hdr [4]byte
	binary.BigEndian.PutUint32(hdr[:], uint32(len(body)))
	if _, err := w.Write(hdr[:]); err != nil {
		return err
	}
	_, err := w.Write(body)
	return err
}

func readZKFrame(r io.Reader) ([]byte, error) {
	var hdr [4]byte
	if _, err := io.ReadFull(r, hdr[:]); err != nil {
		return nil, err
	}
	n := binary.BigEndian.Uint32(hdr[:])
	if n > 64*1024*1024 {
		return nil, fmt.Errorf("zk frame too large: %d", n)
	}
	buf := make([]byte, n)
	if _, err := io.ReadFull(r, buf); err != nil {
		return nil, err
	}
	return buf, nil
}

func (c *zkConn) close() {
	if c == nil || c.conn == nil {
		return
	}
	var b bytes.Buffer
	_ = binary.Write(&b, binary.BigEndian, int32(-11))
	_ = binary.Write(&b, binary.BigEndian, int32(-11))
	_ = c.conn.SetWriteDeadline(time.Now().Add(time.Second))
	_ = writeZKFrame(c.conn, b.Bytes())
	_ = c.conn.Close()
}

func writeZKString(b *bytes.Buffer, s string) {
	_ = binary.Write(b, binary.BigEndian, int32(len(s)))
	b.WriteString(s)
}

func (c *zkConn) call(op int32, path string) (int32, []byte, error) {
	c.xid++
	var b bytes.Buffer
	_ = binary.Write(&b, binary.BigEndian, c.xid)
	_ = binary.Write(&b, binary.BigEndian, op)
	writeZKString(&b, path)
	b.WriteByte(0) // watch=false
	if err := writeZKFrame(c.conn, b.Bytes()); err != nil {
		return 0, nil, err
	}
	for {
		frame, err := readZKFrame(c.conn)
		if err != nil {
			return 0, nil, err
		}
		if len(frame) < 16 {
			return 0, nil, fmt.Errorf("short zk reply (%d bytes)", len(frame))
		}
		rxid := int32(binary.BigEndian.Uint32(frame[0:4]))
		if rxid == -1 || rxid == -2 {
			continue // watch notification or ping
		}
		errCode := int32(binary.BigEndian.Uint32(frame[12:16]))
		return errCode, frame[16:], nil
	}
}

func (c *zkConn) get(path string) (data []byte, ephOwner int64, errCode int32, err error) {
	ec, body, err := c.call(opGet, path)
	if err != nil || ec != zkErrOK {
		return nil, 0, ec, err
	}
	if len(body) < 4 {
		return nil, 0, ec, fmt.Errorf("short zk get body for %s", path)
	}
	dlen := int32(binary.BigEndian.Uint32(body[0:4]))
	pos := 4
	if dlen > 0 {
		if pos+int(dlen) > len(body) {
			return nil, 0, ec, fmt.Errorf("truncated zk data for %s", path)
		}
		data = make([]byte, dlen)
		copy(data, body[pos:pos+int(dlen)])
		pos += int(dlen)
	}
	// Stat layout: czxid(8) mzxid(8) ctime(8) mtime(8) ver(4) cver(4) aver(4) ephemeralOwner(8) ...
	if pos+52 <= len(body) {
		ephOwner = int64(binary.BigEndian.Uint64(body[pos+44 : pos+52]))
	}
	return data, ephOwner, zkErrOK, nil
}

func (c *zkConn) list(path string) ([]string, int32, error) {
	ec, body, err := c.call(opSimpleList, path)
	if err != nil || ec != zkErrOK {
		return nil, ec, err
	}
	if len(body) < 4 {
		return nil, ec, fmt.Errorf("short zk list body for %s", path)
	}
	cnt := int32(binary.BigEndian.Uint32(body[0:4]))
	if cnt <= 0 {
		return nil, zkErrOK, nil
	}
	pos := 4
	kids := make([]string, 0, cnt)
	for i := int32(0); i < cnt; i++ {
		if pos+4 > len(body) {
			return nil, ec, fmt.Errorf("truncated zk list len for %s", path)
		}
		l := int32(binary.BigEndian.Uint32(body[pos : pos+4]))
		pos += 4
		if l < 0 || pos+int(l) > len(body) {
			return nil, ec, fmt.Errorf("truncated zk list child for %s", path)
		}
		kids = append(kids, string(body[pos:pos+int(l)]))
		pos += int(l)
	}
	return kids, zkErrOK, nil
}

// exportZKSubtree concurrently walks all persistent znodes under rootPath via :9181.
func exportZKSubtree(ctx context.Context, addr, rootPath string, workers int) ([]ZNodeExport, ExportStats, error) {
	start := time.Now()
	if workers < 1 {
		workers = 8
	}
	if rootPath == "" {
		rootPath = "/datastore"
	}

	var (
		mu       sync.Mutex
		nodes    []ZNodeExport
		skipped  atomic.Int64
		dataSize atomic.Int64
		firstErr atomic.Value
	)

	// Unbounded work queue with pending counter so workers never deadlock on deep trees.
	queueMu := sync.Mutex{}
	queueCond := sync.NewCond(&queueMu)
	queue := []string{rootPath}
	inflight := 0
	done := false

	var wg sync.WaitGroup
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			cli, err := dialZK(addr, 15*time.Second)
			if err != nil {
				firstErr.CompareAndSwap(nil, err)
				queueMu.Lock()
				done = true
				queueCond.Broadcast()
				queueMu.Unlock()
				return
			}
			defer cli.close()

			for {
				queueMu.Lock()
				for len(queue) == 0 && inflight > 0 && !done && ctx.Err() == nil {
					queueCond.Wait()
				}
				if done || ctx.Err() != nil || (len(queue) == 0 && inflight == 0) {
					queueMu.Unlock()
					return
				}
				p := queue[len(queue)-1]
				queue = queue[:len(queue)-1]
				inflight++
				queueMu.Unlock()

				data, eph, ec, gerr := cli.get(p)
				if gerr != nil {
					firstErr.CompareAndSwap(nil, fmt.Errorf("zk get %s: %w", p, gerr))
					queueMu.Lock()
					inflight--
					done = true
					queueCond.Broadcast()
					queueMu.Unlock()
					return
				}
				var newChildren []string
				if ec == zkErrOK {
					if eph != 0 {
						skipped.Add(1)
					} else {
						mu.Lock()
						nodes = append(nodes, ZNodeExport{Path: p, Data: data})
						mu.Unlock()
						dataSize.Add(int64(len(data)))

						kids, lec, lerr := cli.list(p)
						if lerr != nil {
							firstErr.CompareAndSwap(nil, fmt.Errorf("zk list %s: %w", p, lerr))
							queueMu.Lock()
							inflight--
							done = true
							queueCond.Broadcast()
							queueMu.Unlock()
							return
						}
						if lec == zkErrOK {
							for _, k := range kids {
								if p == "/" {
									newChildren = append(newChildren, "/"+k)
								} else {
									newChildren = append(newChildren, p+"/"+k)
								}
							}
						}
					}
				}

				queueMu.Lock()
				queue = append(queue, newChildren...)
				inflight--
				if len(queue) == 0 && inflight == 0 {
					done = true
				}
				queueCond.Broadcast()
				queueMu.Unlock()
			}
		}()
	}
	wg.Wait()

	if v := firstErr.Load(); v != nil {
		return nil, ExportStats{}, v.(error)
	}
	if ctx.Err() != nil {
		return nil, ExportStats{}, ctx.Err()
	}
	sortParentFirst(nodes)
	stats := ExportStats{
		PersistentNodes:  len(nodes),
		SkippedEphemeral: int(skipped.Load()),
		TotalDataBytes:   dataSize.Load(),
		TreeSHA256:       computeTreeSHA256(nodes),
		Duration:         time.Since(start),
	}
	return nodes, stats, nil
}
