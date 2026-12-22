// Copyright 2025-2026 Hanzo AI Inc. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.

package main

import (
	"context"
	"crypto/mldsa"
	"crypto/tls"
	"encoding/base64"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"sort"
	"sync"
	"sync/atomic"
	"time"
)

// Native pipelined Pure-PQ ZAP wire constants matching hanzoai/node quasar_zap.rs
// and hanzoai/datastore src/Common/ZooKeeper/QuasarWire.h.
const (
	zapOpClientApplyBatch       uint16 = 0x39
	zapOpClientReadLinearizable uint16 = 0x3A
	zapOpClientWatchSubscribe   uint16 = 0x3B
	zapOpClientWatchEvent       uint16 = 0x3C
	zapOpClientApplyReply       uint16 = 0x3D

	zapWireVersion2      uint16 = 2
	zapHeaderSize               = 16
	zapMaxNodeIDLen             = 60
	zapCorrelatedHdrSize        = 8
	zapReqFlagReq        uint32 = 1
	zapReqFlagResp       uint32 = 2
	zapMaxFrameSize      uint32 = 64 * 1024 * 1024
)

// ClickHouse Keeper / ZooKeeper opcodes matching ZooKeeperConstants.h & quasar_zap.rs.
const (
	opCreate          int32 = 1
	opRemove          int32 = 2
	opExists          int32 = 3
	opGet             int32 = 4
	opSet             int32 = 5
	opSimpleList      int32 = 8
	opList            int32 = 12
	opMulti           int32 = 14
	opCreateIfNotEx   int32 = 502
	opRemoveRecursive int32 = 503
)

const (
	zkErrOK         int32 = 0
	zkErrNoNode     int32 = -101
	zkErrNodeExists int32 = -110
)

type QuasarCert struct {
	ChainID        uint32
	Epoch          uint64
	Height         uint64
	PrevHash       [32]byte
	ValueHash      [32]byte
	FinalityDigest []byte
	AggregateBLS   []byte
	MLDSASigs      map[string][]byte
}

type QuasarResult struct {
	Data []byte
	Err  string
}

type QuasarApplyResponse struct {
	ReqID     uint64
	OK        bool
	Err       string
	Epoch     uint64
	Height    uint64
	StateHash [32]byte
	Results   []QuasarResult
	Cert      *QuasarCert
}

type QuasarReadResponse struct {
	OK        bool
	Err       string
	Epoch     uint64
	Height    uint64
	StateHash [32]byte
	Data      []byte
}

type QuasarFinalizedAck struct {
	OK     bool
	Height uint64
	Err    string
}

type WireStat struct {
	Czxid          int64 `json:"czxid"`
	Mzxid          int64 `json:"mzxid"`
	Ctime          int64 `json:"ctime"`
	Mtime          int64 `json:"mtime"`
	Version        int32 `json:"version"`
	Cversion       int32 `json:"cversion"`
	Aversion       int32 `json:"aversion"`
	EphemeralOwner int64 `json:"ephemeral_owner"`
	DataLength     int32 `json:"data_length"`
	NumChildren    int32 `json:"num_children"`
	Pzxid          int64 `json:"pzxid"`
}

type WireKeeperReq struct {
	XID         int64           `json:"xid,omitempty"`
	Op          int32           `json:"op"`
	Path        string          `json:"path,omitempty"`
	Data        string          `json:"data,omitempty"`
	Flags       int32           `json:"flags,omitempty"`
	Version     int32           `json:"version,omitempty"`
	RemoveLimit uint32          `json:"remove_limit,omitempty"`
	SubRequests []WireKeeperReq `json:"sub_requests,omitempty"`
}

type WireMutation struct {
	Kind      uint8          `json:"kind"`
	SessionID int64          `json:"session_id,omitempty"`
	TimeoutMs int32          `json:"timeout_ms,omitempty"`
	Password  []uint8        `json:"password,omitempty"`
	Request   *WireKeeperReq `json:"request,omitempty"`
}

type WireKeeperResp struct {
	XID         int64            `json:"XID"`
	Zxid        int64            `json:"Zxid"`
	Err         int32            `json:"Err"`
	Op          int32            `json:"Op"`
	PathCreated string           `json:"PathCreated"`
	Data        *string          `json:"Data"`
	Stat        WireStat         `json:"Stat"`
	Children    []string         `json:"Children"`
	SubResps    []WireKeeperResp `json:"SubResps"`
	MultiFailed bool             `json:"MultiFailed"`
}

func (r *WireKeeperResp) DecodedData() ([]byte, error) {
	if r.Data == nil || *r.Data == "" {
		return nil, nil
	}
	return base64.StdEncoding.DecodeString(*r.Data)
}

// --- Binary ZAP v2 framing codecs ---

func encodeZAPNodeIDHandshake(nodeID string) []byte {
	n := len(nodeID)
	if n > zapMaxNodeIDLen {
		n = zapMaxNodeIDLen
	}
	buf := make([]byte, zapHeaderSize+64)
	buf[0], buf[1], buf[2], buf[3] = 'Z', 'A', 'P', 0
	binary.LittleEndian.PutUint16(buf[4:6], zapWireVersion2)
	binary.LittleEndian.PutUint16(buf[6:8], 0)
	binary.LittleEndian.PutUint32(buf[8:12], zapHeaderSize)
	binary.LittleEndian.PutUint32(buf[12:16], uint32(len(buf)))
	copy(buf[zapHeaderSize:zapHeaderSize+n], nodeID[:n])
	binary.LittleEndian.PutUint32(buf[zapHeaderSize+zapMaxNodeIDLen:zapHeaderSize+64], uint32(n))
	return buf
}

func decodeZAPNodeIDHandshake(raw []byte) (string, bool) {
	if len(raw) < zapHeaderSize+64 || raw[0] != 'Z' || raw[1] != 'A' || raw[2] != 'P' || raw[3] != 0 {
		return "", false
	}
	ver := binary.LittleEndian.Uint16(raw[4:6])
	if ver != 1 && ver != zapWireVersion2 {
		return "", false
	}
	rootOff := binary.LittleEndian.Uint32(raw[8:12])
	totalSz := binary.LittleEndian.Uint32(raw[12:16])
	if totalSz < zapHeaderSize || int(totalSz) > len(raw) || rootOff+64 > totalSz {
		return "", false
	}
	idLen := binary.LittleEndian.Uint32(raw[rootOff+zapMaxNodeIDLen : rootOff+64])
	if idLen == 0 || idLen > zapMaxNodeIDLen {
		return "", false
	}
	return string(raw[rootOff : rootOff+idLen]), true
}

func encodeZAPRaw(op uint16, payload []byte) []byte {
	total := zapHeaderSize + 8 + len(payload)
	buf := make([]byte, total)
	buf[0], buf[1], buf[2], buf[3] = 'Z', 'A', 'P', 0
	binary.LittleEndian.PutUint16(buf[4:6], zapWireVersion2)
	binary.LittleEndian.PutUint16(buf[6:8], op<<8)
	binary.LittleEndian.PutUint32(buf[8:12], zapHeaderSize)
	binary.LittleEndian.PutUint32(buf[12:16], uint32(total))
	if len(payload) > 0 {
		binary.LittleEndian.PutUint32(buf[zapHeaderSize:zapHeaderSize+4], 8)
		binary.LittleEndian.PutUint32(buf[zapHeaderSize+4:zapHeaderSize+8], uint32(len(payload)))
		copy(buf[zapHeaderSize+8:], payload)
	}
	return buf
}

func decodeZAPRaw(raw []byte) (uint16, []byte, bool) {
	if len(raw) < zapHeaderSize+8 || raw[0] != 'Z' || raw[1] != 'A' || raw[2] != 'P' || raw[3] != 0 {
		return 0, nil, false
	}
	ver := binary.LittleEndian.Uint16(raw[4:6])
	if ver != 1 && ver != zapWireVersion2 {
		return 0, nil, false
	}
	flags := binary.LittleEndian.Uint16(raw[6:8])
	rootOff := binary.LittleEndian.Uint32(raw[8:12])
	totalSz := binary.LittleEndian.Uint32(raw[12:16])
	if totalSz < zapHeaderSize+8 || int(totalSz) > len(raw) || rootOff+8 > totalSz {
		return 0, nil, false
	}
	op := flags >> 8
	relOff := int32(binary.LittleEndian.Uint32(raw[rootOff : rootOff+4]))
	pLen := binary.LittleEndian.Uint32(raw[rootOff+4 : rootOff+8])
	if pLen == 0 {
		return op, nil, true
	}
	dataPos := int64(rootOff) + int64(relOff)
	if dataPos < zapHeaderSize || uint64(dataPos)+uint64(pLen) > uint64(totalSz) {
		return 0, nil, false
	}
	out := make([]byte, pLen)
	copy(out, raw[dataPos:dataPos+int64(pLen)])
	return op, out, true
}

func wrapZAPCorrelated(corrID, flag uint32, zapMsg []byte) []byte {
	out := make([]byte, zapCorrelatedHdrSize+len(zapMsg))
	binary.LittleEndian.PutUint32(out[0:4], corrID)
	binary.LittleEndian.PutUint32(out[4:8], flag)
	copy(out[zapCorrelatedHdrSize:], zapMsg)
	return out
}

func unwrapZAPCorrelated(frame []byte) (uint32, uint32, []byte, bool) {
	if len(frame) < zapCorrelatedHdrSize+zapHeaderSize {
		return 0, 0, nil, false
	}
	flag := binary.LittleEndian.Uint32(frame[4:8])
	if flag != zapReqFlagReq && flag != zapReqFlagResp {
		return 0, 0, nil, false
	}
	if frame[8] != 'Z' || frame[9] != 'A' || frame[10] != 'P' || frame[11] != 0 {
		return 0, 0, nil, false
	}
	return binary.LittleEndian.Uint32(frame[0:4]), flag, frame[zapCorrelatedHdrSize:], true
}

// --- Big-endian Quasar RPC binary codecs ---

type binReaderBE struct {
	b   []byte
	pos int
}

func (r *binReaderBE) readBool() (bool, bool) {
	if r.pos >= len(r.b) {
		return false, false
	}
	v := r.b[r.pos] != 0
	r.pos++
	return v, true
}

func (r *binReaderBE) readU32() (uint32, bool) {
	if r.pos+4 > len(r.b) {
		return 0, false
	}
	v := binary.BigEndian.Uint32(r.b[r.pos : r.pos+4])
	r.pos += 4
	return v, true
}

func (r *binReaderBE) readU64() (uint64, bool) {
	if r.pos+8 > len(r.b) {
		return 0, false
	}
	v := binary.BigEndian.Uint64(r.b[r.pos : r.pos+8])
	r.pos += 8
	return v, true
}

func (r *binReaderBE) readHash32() ([32]byte, bool) {
	var h [32]byte
	if r.pos+32 > len(r.b) {
		return h, false
	}
	copy(h[:], r.b[r.pos:r.pos+32])
	r.pos += 32
	return h, true
}

func (r *binReaderBE) readBytes() ([]byte, bool) {
	n, ok := r.readU32()
	if !ok || r.pos+int(n) > len(r.b) {
		return nil, false
	}
	out := make([]byte, n)
	copy(out, r.b[r.pos:r.pos+int(n)])
	r.pos += int(n)
	return out, true
}

func (r *binReaderBE) readString() (string, bool) {
	b, ok := r.readBytes()
	if !ok {
		return "", false
	}
	return string(b), true
}

func appendBytesBE(dst, b []byte) []byte {
	dst = binary.BigEndian.AppendUint32(dst, uint32(len(b)))
	return append(dst, b...)
}

func appendStringBE(dst []byte, s string) []byte {
	dst = binary.BigEndian.AppendUint32(dst, uint32(len(s)))
	return append(dst, s...)
}

func appendQuasarCert(dst []byte, c *QuasarCert) []byte {
	dst = binary.BigEndian.AppendUint32(dst, c.ChainID)
	dst = binary.BigEndian.AppendUint64(dst, c.Epoch)
	dst = binary.BigEndian.AppendUint64(dst, c.Height)
	dst = append(dst, c.PrevHash[:]...)
	dst = append(dst, c.ValueHash[:]...)
	dst = appendBytesBE(dst, c.FinalityDigest)
	dst = appendBytesBE(dst, c.AggregateBLS)
	keys := make([]string, 0, len(c.MLDSASigs))
	for k := range c.MLDSASigs {
		keys = append(keys, k)
	}
	sort.Strings(keys)
	dst = binary.BigEndian.AppendUint32(dst, uint32(len(keys)))
	for _, k := range keys {
		dst = appendStringBE(dst, k)
		dst = appendBytesBE(dst, c.MLDSASigs[k])
	}
	return dst
}

func readQuasarCert(r *binReaderBE) (*QuasarCert, bool) {
	c := &QuasarCert{MLDSASigs: make(map[string][]byte)}
	var ok bool
	if c.ChainID, ok = r.readU32(); !ok {
		return nil, false
	}
	if c.Epoch, ok = r.readU64(); !ok {
		return nil, false
	}
	if c.Height, ok = r.readU64(); !ok {
		return nil, false
	}
	if c.PrevHash, ok = r.readHash32(); !ok {
		return nil, false
	}
	if c.ValueHash, ok = r.readHash32(); !ok {
		return nil, false
	}
	if c.FinalityDigest, ok = r.readBytes(); !ok {
		return nil, false
	}
	if c.AggregateBLS, ok = r.readBytes(); !ok {
		return nil, false
	}
	n, ok := r.readU32()
	if !ok || n > 1024 {
		return nil, false
	}
	for i := uint32(0); i < n; i++ {
		k, ok1 := r.readString()
		v, ok2 := r.readBytes()
		if !ok1 || !ok2 {
			return nil, false
		}
		c.MLDSASigs[k] = v
	}
	return c, true
}

func encodeQuasarApplyReq(reqID uint64, includeCert bool, payloads [][]byte) []byte {
	dst := make([]byte, 0, 16+len(payloads)*64)
	dst = binary.BigEndian.AppendUint64(dst, reqID)
	if includeCert {
		dst = append(dst, 1)
	} else {
		dst = append(dst, 0)
	}
	dst = binary.BigEndian.AppendUint32(dst, uint32(len(payloads)))
	for _, p := range payloads {
		dst = appendBytesBE(dst, p)
	}
	return dst
}

func decodeQuasarApplyResp(raw []byte) (*QuasarApplyResponse, bool) {
	r := &binReaderBE{b: raw}
	resp := &QuasarApplyResponse{}
	var ok bool
	if resp.ReqID, ok = r.readU64(); !ok {
		return nil, false
	}
	if resp.OK, ok = r.readBool(); !ok {
		return nil, false
	}
	if resp.Err, ok = r.readString(); !ok {
		return nil, false
	}
	if resp.Epoch, ok = r.readU64(); !ok {
		return nil, false
	}
	if resp.Height, ok = r.readU64(); !ok {
		return nil, false
	}
	if resp.StateHash, ok = r.readHash32(); !ok {
		return nil, false
	}
	n, ok := r.readU32()
	if !ok || n > 65536 {
		return nil, false
	}
	resp.Results = make([]QuasarResult, n)
	for i := uint32(0); i < n; i++ {
		if resp.Results[i].Data, ok = r.readBytes(); !ok {
			return nil, false
		}
		if resp.Results[i].Err, ok = r.readString(); !ok {
			return nil, false
		}
	}
	hasCert, ok := r.readBool()
	if !ok {
		return nil, false
	}
	if hasCert {
		cert, ok := readQuasarCert(r)
		if !ok {
			return nil, false
		}
		resp.Cert = cert
	}
	return resp, true
}

func decodeQuasarReadResp(raw []byte) (*QuasarReadResponse, bool) {
	r := &binReaderBE{b: raw}
	resp := &QuasarReadResponse{}
	var ok bool
	if resp.OK, ok = r.readBool(); !ok {
		return nil, false
	}
	if resp.Err, ok = r.readString(); !ok {
		return nil, false
	}
	if resp.Epoch, ok = r.readU64(); !ok {
		return nil, false
	}
	if resp.Height, ok = r.readU64(); !ok {
		return nil, false
	}
	if resp.StateHash, ok = r.readHash32(); !ok {
		return nil, false
	}
	if resp.Data, ok = r.readBytes(); !ok {
		return nil, false
	}
	return resp, true
}

func decodeQuasarFinalizedAck(raw []byte) (*QuasarFinalizedAck, bool) {
	r := &binReaderBE{b: raw}
	ack := &QuasarFinalizedAck{}
	var ok bool
	if ack.OK, ok = r.readBool(); !ok {
		return nil, false
	}
	if ack.Height, ok = r.readU64(); !ok {
		return nil, false
	}
	if ack.Err, ok = r.readString(); !ok {
		return nil, false
	}
	return ack, true
}

// --- Pure-PQ ZAP Client ---

type QuasarZAPClient struct {
	conn       net.Conn
	peerID     string
	validators map[string]*mldsa.PublicKey
	threshold  int

	writeMu sync.Mutex
	mu      sync.Mutex
	closed  bool
	closeCh chan struct{}
	err     error

	nextCorr  atomic.Uint32
	nextReqID atomic.Uint64

	pendingCorr  map[uint32]chan []byte
	pendingApply map[uint64]chan *QuasarApplyResponse
}

func DialQuasarZAP(ctx context.Context, addr, clientID string, tlsCfg *tls.Config, validators map[string]*mldsa.PublicKey, threshold int) (*QuasarZAPClient, error) {
	if tlsCfg == nil {
		return nil, errors.New("pure-PQ TLS config is required")
	}
	d := &tls.Dialer{
		NetDialer: &net.Dialer{Timeout: 10 * time.Second},
		Config:    tlsCfg,
	}
	conn, err := d.DialContext(ctx, "tcp", addr)
	if err != nil {
		return nil, fmt.Errorf("dial pure-PQ ZAP %s: %w", addr, err)
	}
	if clientID == "" {
		clientID = fmt.Sprintf("quasarmigrate-%d", time.Now().UnixNano())
	}
	hs := encodeZAPNodeIDHandshake(clientID)
	if err := writeZAPStreamFrame(conn, hs); err != nil {
		_ = conn.Close()
		return nil, fmt.Errorf("write ZAP handshake: %w", err)
	}
	peerHS, err := readZAPStreamFrame(conn)
	if err != nil {
		_ = conn.Close()
		return nil, fmt.Errorf("read ZAP handshake: %w", err)
	}
	peerID, ok := decodeZAPNodeIDHandshake(peerHS)
	if !ok {
		_ = conn.Close()
		return nil, errors.New("malformed peer ZAP NodeID handshake")
	}
	c := &QuasarZAPClient{
		conn:         conn,
		peerID:       peerID,
		validators:   validators,
		threshold:    threshold,
		closeCh:      make(chan struct{}),
		pendingCorr:  make(map[uint32]chan []byte),
		pendingApply: make(map[uint64]chan *QuasarApplyResponse),
	}
	go c.readLoop()
	return c, nil
}

func writeZAPStreamFrame(w io.Writer, frame []byte) error {
	var lenBuf [4]byte
	binary.LittleEndian.PutUint32(lenBuf[:], uint32(len(frame)))
	if _, err := w.Write(lenBuf[:]); err != nil {
		return err
	}
	_, err := w.Write(frame)
	return err
}

func readZAPStreamFrame(r io.Reader) ([]byte, error) {
	var lenBuf [4]byte
	if _, err := io.ReadFull(r, lenBuf[:]); err != nil {
		return nil, err
	}
	n := binary.LittleEndian.Uint32(lenBuf[:])
	if n == 0 || n > zapMaxFrameSize {
		return nil, fmt.Errorf("invalid ZAP frame length %d", n)
	}
	buf := make([]byte, n)
	if _, err := io.ReadFull(r, buf); err != nil {
		return nil, err
	}
	return buf, nil
}

func (c *QuasarZAPClient) PeerID() string { return c.peerID }

func (c *QuasarZAPClient) Close() error {
	c.mu.Lock()
	if !c.closed {
		c.closed = true
		close(c.closeCh)
	}
	c.mu.Unlock()
	return c.conn.Close()
}

func (c *QuasarZAPClient) readLoop() {
	for {
		frame, err := readZAPStreamFrame(c.conn)
		if err != nil {
			c.mu.Lock()
			if !c.closed {
				c.closed = true
				c.err = err
				close(c.closeCh)
			}
			c.mu.Unlock()
			return
		}
		if corrID, flag, inner, ok := unwrapZAPCorrelated(frame); ok && flag == zapReqFlagResp {
			c.mu.Lock()
			ch := c.pendingCorr[corrID]
			delete(c.pendingCorr, corrID)
			c.mu.Unlock()
			if ch != nil {
				ch <- inner
			}
			continue
		}
		op, payload, ok := decodeZAPRaw(frame)
		if !ok {
			continue
		}
		if op == zapOpClientApplyReply {
			if resp, ok := decodeQuasarApplyResp(payload); ok {
				c.mu.Lock()
				ch := c.pendingApply[resp.ReqID]
				delete(c.pendingApply, resp.ReqID)
				c.mu.Unlock()
				if ch != nil {
					ch <- resp
				}
			}
		}
	}
}

func (c *QuasarZAPClient) callCorrelated(ctx context.Context, op uint16, payload []byte) (uint16, []byte, error) {
	corrID := c.nextCorr.Add(1)
	ch := make(chan []byte, 1)
	c.mu.Lock()
	if c.closed {
		err := c.err
		c.mu.Unlock()
		if err == nil {
			err = errors.New("connection closed")
		}
		return 0, nil, err
	}
	c.pendingCorr[corrID] = ch
	c.mu.Unlock()

	frame := wrapZAPCorrelated(corrID, zapReqFlagReq, encodeZAPRaw(op, payload))
	c.writeMu.Lock()
	err := writeZAPStreamFrame(c.conn, frame)
	c.writeMu.Unlock()
	if err != nil {
		c.mu.Lock()
		delete(c.pendingCorr, corrID)
		c.mu.Unlock()
		return 0, nil, err
	}

	select {
	case inner := <-ch:
		rop, rpayload, ok := decodeZAPRaw(inner)
		if !ok {
			return 0, nil, errors.New("malformed ZAP response frame")
		}
		return rop, rpayload, nil
	case <-c.closeCh:
		c.mu.Lock()
		err := c.err
		c.mu.Unlock()
		if err == nil {
			err = errors.New("connection closed")
		}
		return 0, nil, err
	case <-ctx.Done():
		c.mu.Lock()
		delete(c.pendingCorr, corrID)
		c.mu.Unlock()
		return 0, nil, ctx.Err()
	}
}

// ApplyBatch sends a 0x39 ApplyBatch mutation list, awaits both the correlated
// accept ack and the 0x3D ApplyReply, and verifies QuasarCert if includeCert is set.
func (c *QuasarZAPClient) ApplyBatch(ctx context.Context, includeCert bool, payloads [][]byte) (*QuasarApplyResponse, error) {
	reqID := c.nextReqID.Add(1)
	replyCh := make(chan *QuasarApplyResponse, 1)
	c.mu.Lock()
	if c.closed {
		c.mu.Unlock()
		return nil, errors.New("connection closed")
	}
	c.pendingApply[reqID] = replyCh
	c.mu.Unlock()

	reqBytes := encodeQuasarApplyReq(reqID, includeCert, payloads)
	_, ackBytes, err := c.callCorrelated(ctx, zapOpClientApplyBatch, reqBytes)
	if err != nil {
		c.mu.Lock()
		delete(c.pendingApply, reqID)
		c.mu.Unlock()
		return nil, err
	}
	ack, ok := decodeQuasarFinalizedAck(ackBytes)
	if !ok {
		c.mu.Lock()
		delete(c.pendingApply, reqID)
		c.mu.Unlock()
		return nil, errors.New("malformed ApplyBatch ack")
	}
	if !ack.OK {
		c.mu.Lock()
		delete(c.pendingApply, reqID)
		c.mu.Unlock()
		return nil, fmt.Errorf("ApplyBatch rejected: %s", ack.Err)
	}

	select {
	case resp := <-replyCh:
		if !resp.OK {
			return resp, fmt.Errorf("ApplyBatch failed: %s", resp.Err)
		}
		if includeCert {
			if err := verifyQuasarCert(resp.Cert, resp.Epoch, resp.Height, c.threshold, c.validators); err != nil {
				return resp, err
			}
		}
		return resp, nil
	case <-c.closeCh:
		return nil, errors.New("connection closed awaiting ApplyReply")
	case <-ctx.Done():
		c.mu.Lock()
		delete(c.pendingApply, reqID)
		c.mu.Unlock()
		return nil, ctx.Err()
	}
}

// ReadLinearizable sends a 0x3A ReadLinearizable Keeper query.
func (c *QuasarZAPClient) ReadLinearizable(ctx context.Context, req WireKeeperReq) (*WireKeeperResp, *QuasarReadResponse, error) {
	rawReq, err := json.Marshal(req)
	if err != nil {
		return nil, nil, err
	}
	_, respBytes, err := c.callCorrelated(ctx, zapOpClientReadLinearizable, rawReq)
	if err != nil {
		return nil, nil, err
	}
	qr, ok := decodeQuasarReadResp(respBytes)
	if !ok {
		return nil, nil, errors.New("malformed ReadLinearizable response")
	}
	if !qr.OK {
		return nil, qr, fmt.Errorf("ReadLinearizable failed: %s", qr.Err)
	}
	var kr WireKeeperResp
	if err := json.Unmarshal(qr.Data, &kr); err != nil {
		return nil, qr, fmt.Errorf("decode Keeper response JSON: %w", err)
	}
	return &kr, qr, nil
}

// UpsertNodes writes a batch of persistent znodes in a single atomic OP_MULTI
// (14) transaction (1 zapdb-3 Quasar commit per batch instead of 1 per znode).
// Uses opCreate (1) so existing nodes trigger ZNODEEXISTS and fall back cleanly
// to per-item Create + Set (guaranteeing updated data overwrites stale pre-seed).
func (c *QuasarZAPClient) UpsertNodes(ctx context.Context, nodes []ZNodeExport, includeCert bool) (int, error) {
	if len(nodes) == 0 {
		return 0, nil
	}
	subs := make([]WireKeeperReq, 0, len(nodes))
	for _, n := range nodes {
		subs = append(subs, WireKeeperReq{
			Op:   opCreate,
			Path: n.Path,
			Data: base64.StdEncoding.EncodeToString(n.Data),
		})
	}
	multiMut := WireMutation{
		Kind: 1,
		Request: &WireKeeperReq{
			Op:          opMulti,
			SubRequests: subs,
		},
	}
	mb, err := json.Marshal(multiMut)
	if err != nil {
		return 0, err
	}
	resp, err := c.ApplyBatch(ctx, includeCert, [][]byte{mb})
	if err != nil {
		return 0, err
	}
	if len(resp.Results) == 1 && resp.Results[0].Err == "" {
		var kr WireKeeperResp
		if jerr := json.Unmarshal(resp.Results[0].Data, &kr); jerr == nil && !kr.MultiFailed && kr.Err == zkErrOK {
			return len(nodes), nil
		}
	}

	// Fallback: per-item Create / Set for partial-existing updates (overwrites changed data).
	payloads := make([][]byte, 0, len(nodes))
	for _, n := range nodes {
		m := WireMutation{
			Kind: 1,
			Request: &WireKeeperReq{
				Op:   opCreate,
				Path: n.Path,
				Data: base64.StdEncoding.EncodeToString(n.Data),
			},
		}
		b, err := json.Marshal(m)
		if err != nil {
			return 0, err
		}
		payloads = append(payloads, b)
	}
	resp, err = c.ApplyBatch(ctx, includeCert, payloads)
	if err != nil {
		return 0, err
	}
	if len(resp.Results) != len(nodes) {
		return 0, fmt.Errorf("ApplyBatch result count mismatch: got %d want %d", len(resp.Results), len(nodes))
	}
	// If any existing node needs data update, batch Set calls.
	var updates [][]byte
	for i, r := range resp.Results {
		if r.Err != "" {
			return 0, fmt.Errorf("item %s error: %s", nodes[i].Path, r.Err)
		}
		var kr WireKeeperResp
		if err := json.Unmarshal(r.Data, &kr); err != nil {
			return 0, fmt.Errorf("decode item %s resp: %w", nodes[i].Path, err)
		}
		if kr.Err == zkErrOK {
			continue
		}
		if kr.Err == zkErrNodeExists {
			m := WireMutation{
				Kind: 1,
				Request: &WireKeeperReq{
					Op:      opSet,
					Path:    nodes[i].Path,
					Data:    base64.StdEncoding.EncodeToString(nodes[i].Data),
					Version: -1,
				},
			}
			b, err := json.Marshal(m)
			if err != nil {
				return 0, err
			}
			updates = append(updates, b)
			continue
		}
		return 0, fmt.Errorf("create %s failed with zk err %d", nodes[i].Path, kr.Err)
	}
	if len(updates) > 0 {
		uresp, err := c.ApplyBatch(ctx, includeCert, updates)
		if err != nil {
			return 0, fmt.Errorf("update existing nodes: %w", err)
		}
		for i, r := range uresp.Results {
			var kr WireKeeperResp
			if err := json.Unmarshal(r.Data, &kr); err != nil || kr.Err != zkErrOK {
				return 0, fmt.Errorf("set existing item[%d] failed: err=%v zk=%d", i, err, kr.Err)
			}
		}
	}
	return len(nodes), nil
}

// DeleteNodes removes a batch of leaf znodes (same depth, deepest-first) via OP_REMOVE.
func (c *QuasarZAPClient) DeleteNodes(ctx context.Context, paths []string, includeCert bool) (int, error) {
	if len(paths) == 0 {
		return 0, nil
	}
	payloads := make([][]byte, 0, len(paths))
	for _, p := range paths {
		m := WireMutation{
			Kind: 1,
			Request: &WireKeeperReq{
				Op:      opRemove,
				Path:    p,
				Version: -1,
			},
		}
		b, err := json.Marshal(m)
		if err != nil {
			return 0, err
		}
		payloads = append(payloads, b)
	}
	resp, err := c.ApplyBatch(ctx, includeCert, payloads)
	if err != nil {
		return 0, err
	}
	if len(resp.Results) != len(paths) {
		return 0, fmt.Errorf("DeleteNodes result count mismatch: got %d want %d", len(resp.Results), len(paths))
	}
	for i, r := range resp.Results {
		if r.Err != "" {
			return 0, fmt.Errorf("delete %s error: %s", paths[i], r.Err)
		}
		var kr WireKeeperResp
		if err := json.Unmarshal(r.Data, &kr); err != nil {
			return 0, fmt.Errorf("decode delete %s resp: %w", paths[i], err)
		}
		if kr.Err != zkErrOK && kr.Err != zkErrNoNode {
			return 0, fmt.Errorf("delete %s failed with zk err %d", paths[i], kr.Err)
		}
	}
	return len(paths), nil
}

// RemoveRecursive removes prefix and all descendants via OP_REMOVE_RECURSIVE (503).
func (c *QuasarZAPClient) RemoveRecursive(ctx context.Context, path string, limit uint32, includeCert bool) error {
	m := WireMutation{
		Kind: 1,
		Request: &WireKeeperReq{
			Op:          opRemoveRecursive,
			Path:        path,
			RemoveLimit: limit,
		},
	}
	b, err := json.Marshal(m)
	if err != nil {
		return err
	}
	resp, err := c.ApplyBatch(ctx, includeCert, [][]byte{b})
	if err != nil {
		return err
	}
	if len(resp.Results) != 1 {
		return fmt.Errorf("unexpected RemoveRecursive result count %d", len(resp.Results))
	}
	var kr WireKeeperResp
	if err := json.Unmarshal(resp.Results[0].Data, &kr); err != nil {
		return err
	}
	if kr.Err != zkErrOK && kr.Err != zkErrNoNode {
		return fmt.Errorf("RemoveRecursive(%s) failed with zk err %d", path, kr.Err)
	}
	return nil
}
