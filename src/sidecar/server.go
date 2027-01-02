// Copyright 2026 XGstudio
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// SPDX-License-Identifier: Apache-2.0

package main

import (
	"context"
	"encoding/binary"
	"encoding/json"
	"errors"
	"io"
	"net"
	"net/http"
	"os"
	"strconv"
	"sync"
	"sync/atomic"
	"time"

	"github.com/pkg/sftp"
	"golang.org/x/crypto/ssh"
)

type sftpConn struct {
	client *sftp.Client
	ssh    *ssh.Client
}

type readStream struct {
	connID  uint32
	file    *sftp.File
	credits chan struct{}
	done    chan struct{}
	once    sync.Once
}

func (s *readStream) stop() {
	s.once.Do(func() {
		close(s.done)
		_ = s.file.Close()
	})
}

type writeChunk struct {
	flags byte
	data  []byte
}

type writeStream struct {
	connID uint32
	file   *sftp.File
	chunks chan writeChunk
	done   chan struct{}
	once   sync.Once
}

func (s *writeStream) stop() {
	s.once.Do(func() {
		close(s.done)
		_ = s.file.Close()
	})
}

type server struct {
	conn io.ReadWriteCloser
	out  chan frame
	ctx  context.Context
	stop context.CancelFunc

	mu      sync.Mutex
	conns   map[uint32]*sftpConn
	cancels map[uint32]context.CancelFunc
	readers map[uint32]*readStream
	writers map[uint32]*writeStream

	nextConn   atomic.Uint32
	wg         sync.WaitGroup
	writerDone chan struct{}
}

func newServer(conn io.ReadWriteCloser) *server {
	ctx, cancel := context.WithCancel(context.Background())
	return &server{
		conn:       conn,
		out:        make(chan frame, 256),
		ctx:        ctx,
		stop:       cancel,
		conns:      make(map[uint32]*sftpConn),
		cancels:    make(map[uint32]context.CancelFunc),
		readers:    make(map[uint32]*readStream),
		writers:    make(map[uint32]*writeStream),
		writerDone: make(chan struct{}),
	}
}

func (s *server) send(f frame) bool {
	select {
	case s.out <- f:
		return true
	case <-s.ctx.Done():
		return false
	}
}

func (s *server) writerLoop() {
	defer close(s.writerDone)
	for {
		select {
		case <-s.ctx.Done():
			return
		case f := <-s.out:
			if err := writeFrame(s.conn, f); err != nil {
				s.stop()
				return
			}
		}
	}
}

func (s *server) serve() error {
	hello, err := readFrame(s.conn)
	if err != nil {
		return err
	}
	if hello.typ != frameHello || len(hello.payload) != 8 {
		_ = writeFrame(s.conn, errorFrame(hello.req, "handshake", "hello required"))
		return errors.New("handshake: expected hello")
	}
	version := binary.LittleEndian.Uint32(hello.payload[0:4])
	if version != protoVersion {
		_ = writeFrame(s.conn, errorFrame(hello.req, "version_mismatch", "unsupported protocol version"))
		return errors.New("handshake: version mismatch")
	}
	welcome := make([]byte, 8)
	binary.LittleEndian.PutUint32(welcome[0:4], protoVersion)
	binary.LittleEndian.PutUint32(welcome[4:8], maxFrameSize)
	if err := writeFrame(s.conn, frame{typ: frameWelcome, payload: welcome}); err != nil {
		return err
	}

	go s.writerLoop()
	defer func() {
		s.stop()
		s.closeAll()
		_ = s.conn.Close()
		<-s.writerDone
		s.wg.Wait()
	}()

	for {
		f, err := readFrame(s.conn)
		if err != nil {
			return err
		}
		s.dispatch(f)
	}
}

func (s *server) dispatch(f frame) {
	switch f.typ {
	case frameConnect:
		s.handleConnect(f.req, f.payload)
	case frameList:
		s.handleList(f.req, f.payload)
	case frameOpenRead:
		s.handleOpenRead(f.req, f.payload)
	case frameReadCredit:
		if credit, err := decodeCredit(f.payload); err == nil {
			s.mu.Lock()
			rs := s.readers[f.req]
			s.mu.Unlock()
			if rs != nil {
				for i := uint32(0); i < credit && i < maxCredits; i++ {
					select {
					case rs.credits <- struct{}{}:
					default:
					}
				}
			}
		}
	case frameOpenWrite:
		s.handleOpenWrite(f.req, f.payload)
	case frameWriteChunk:
		s.handleWriteChunk(f)
	case frameCloseStream:
		s.handleCloseStream(f.req)
	case frameCancel:
		var r struct {
			Req uint32 `json:"reqId"`
		}
		if json.Unmarshal(f.payload, &r) == nil {
			s.mu.Lock()
			cancel := s.cancels[r.Req]
			s.mu.Unlock()
			if cancel != nil {
				cancel()
			}
		}
	case frameDisconnect:
		var r struct {
			ConnID uint32 `json:"connId"`
		}
		if json.Unmarshal(f.payload, &r) == nil {
			s.dropConn(r.ConnID)
			s.send(jsonFrame(frameDisconnected, f.req, r))
		}
	case frameGitHubList:
		s.handleGitHubList(f.req, f.payload)
	case frameGitHubDownload:
		s.handleGitHubDownload(f.req, f.payload)
	case frameHello:
		s.send(errorFrame(f.req, "handshake", "already initialized"))
	default:
		s.send(errorFrame(f.req, "unknown_frame", "unknown frame type"))
	}
}

func (s *server) handleGitHubList(req uint32, payload []byte) {
	var r struct {
		Location string `json:"location"`
	}
	if err := json.Unmarshal(payload, &r); err != nil || r.Location == "" {
		s.send(errorFrame(req, "bad_request", "GitHub location is required"))
		return
	}
	ctx, cancel := context.WithCancel(s.ctx)
	s.addCancel(req, cancel)
	s.wg.Add(1)
	go func() {
		defer s.wg.Done()
		defer cancel()
		defer s.removeCancel(req)
		reply, err := githubList(ctx, &http.Client{Timeout: 35 * time.Second}, r.Location)
		if err != nil {
			if ctx.Err() != nil {
				s.send(errorFrame(req, "cancelled", "cancelled"))
			} else {
				s.send(errorFrame(req, "github_list_failed", err.Error()))
			}
			return
		}
		for {
			batch := reply
			n := min(listBatch, len(reply.Entries))
			batch.Entries, reply.Entries = reply.Entries[:n], reply.Entries[n:]
			batch.Done = len(reply.Entries) == 0
			if ctx.Err() != nil {
				s.send(errorFrame(req, "cancelled", "cancelled"))
				return
			}
			f := jsonFrame(frameGitHubListChunk, req, batch)
			if len(f.payload) > maxFrameSize {
				s.send(errorFrame(req, "github_list_failed", "GitHub：响应过大"))
				return
			}
			if !s.send(f) || batch.Done {
				return
			}
		}
	}()
}

func (s *server) handleGitHubDownload(req uint32, payload []byte) {
	var r struct {
		Location string `json:"location"`
	}
	if err := json.Unmarshal(payload, &r); err != nil || r.Location == "" {
		s.send(errorFrame(req, "bad_request", "GitHub location is required"))
		return
	}
	ctx, cancel := context.WithCancel(s.ctx)
	s.addCancel(req, cancel)
	s.wg.Add(1)
	go func() {
		defer s.wg.Done()
		defer cancel()
		defer s.removeCancel(req)
		err := githubDownload(ctx, &http.Client{Timeout: 2 * time.Minute}, r.Location, func(chunk []byte) bool {
			return s.send(frame{typ: frameGitHubDownloadChunk, req: req, payload: chunk})
		})
		if err != nil {
			if ctx.Err() != nil {
				s.send(errorFrame(req, "cancelled", "cancelled"))
			} else {
				s.send(errorFrame(req, "github_download_failed", err.Error()))
			}
		}
	}()
}

func (s *server) addCancel(req uint32, cancel context.CancelFunc) {
	s.mu.Lock()
	s.cancels[req] = cancel
	s.mu.Unlock()
}

func (s *server) removeCancel(req uint32) {
	s.mu.Lock()
	delete(s.cancels, req)
	s.mu.Unlock()
}

func (s *server) getConn(id uint32) *sftpConn {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.conns[id]
}

func (s *server) handleConnect(req uint32, payload []byte) {
	var r connectRequest
	if err := json.Unmarshal(payload, &r); err != nil {
		s.send(errorFrame(req, "bad_request", err.Error()))
		return
	}
	if r.Port <= 0 || r.Port > 65535 {
		r.Port = 22
	}
	if r.Host == "" || r.User == "" {
		s.send(errorFrame(req, "bad_request", "host and user are required"))
		return
	}
	ctx, cancel := context.WithTimeout(s.ctx, 20*time.Second)
	s.addCancel(req, cancel)
	s.wg.Add(1)
	go func() {
		defer s.wg.Done()
		defer cancel()
		defer s.removeCancel(req)
		client, sshClient, err := dialSFTP(ctx, r)
		if err != nil {
			s.send(errorFrame(req, "connect_failed", err.Error()))
			return
		}
		id := s.nextConn.Add(1)
		s.mu.Lock()
		s.conns[id] = &sftpConn{client: client, ssh: sshClient}
		s.mu.Unlock()
		home, _ := client.Getwd()
		s.send(jsonFrame(frameConnected, req, connectReply{ConnID: id, Home: home}))
	}()
}

func dialSFTP(ctx context.Context, r connectRequest) (*sftp.Client, *ssh.Client, error) {
	var auths []ssh.AuthMethod
	if r.Password != "" {
		auths = append(auths, ssh.Password(r.Password))
	}
	if r.KeyPath != "" {
		raw, err := os.ReadFile(r.KeyPath)
		if err != nil {
			return nil, nil, err
		}
		var signer ssh.Signer
		if r.Passphrase != "" {
			signer, err = ssh.ParsePrivateKeyWithPassphrase(raw, []byte(r.Passphrase))
		} else {
			signer, err = ssh.ParsePrivateKey(raw)
		}
		if err != nil {
			return nil, nil, err
		}
		auths = append(auths, ssh.PublicKeys(signer))
	}
	if len(auths) == 0 {
		return nil, nil, errors.New("no authentication method")
	}
	config := &ssh.ClientConfig{
		User:            r.User,
		Auth:            auths,
		HostKeyCallback: ssh.InsecureIgnoreHostKey(),
		Timeout:         15 * time.Second,
	}
	addr := net.JoinHostPort(r.Host, strconv.Itoa(r.Port))
	dialer := net.Dialer{Timeout: 15 * time.Second}
	raw, err := dialer.DialContext(ctx, "tcp", addr)
	if err != nil {
		return nil, nil, err
	}
	if deadline, ok := ctx.Deadline(); ok {
		_ = raw.SetDeadline(deadline)
	}
	sshConn, chans, reqs, err := ssh.NewClientConn(raw, addr, config)
	if err != nil {
		_ = raw.Close()
		return nil, nil, err
	}
	_ = raw.SetDeadline(time.Time{})
	sshClient := ssh.NewClient(sshConn, chans, reqs)
	client, err := sftp.NewClient(sshClient)
	if err != nil {
		_ = sshClient.Close()
		return nil, nil, err
	}
	return client, sshClient, nil
}

func (s *server) handleList(req uint32, payload []byte) {
	var r listRequest
	if err := json.Unmarshal(payload, &r); err != nil {
		s.send(errorFrame(req, "bad_request", err.Error()))
		return
	}
	ctx, cancel := context.WithCancel(s.ctx)
	s.addCancel(req, cancel)
	s.wg.Add(1)
	go func() {
		defer s.wg.Done()
		defer cancel()
		defer s.removeCancel(req)
		conn := s.getConn(r.ConnID)
		if conn == nil {
			s.send(errorFrame(req, "no_connection", "connection not found"))
			return
		}
		path := r.Path
		if path == "" {
			path = "."
		}
		infos, err := conn.client.ReadDirContext(ctx, path)
		if err != nil {
			if ctx.Err() != nil {
				s.send(errorFrame(req, "cancelled", "cancelled"))
			} else {
				s.send(errorFrame(req, "list_failed", err.Error()))
			}
			return
		}
		entries := make([]listEntry, 0, len(infos))
		for _, info := range infos {
			mode := info.Mode()
			entries = append(entries, listEntry{
				Name:    info.Name(),
				Size:    info.Size(),
				Mode:    uint32(mode.Perm()),
				ModTime: info.ModTime().Unix(),
				Dir:     mode.IsDir(),
				Link:    mode&os.ModeSymlink != 0,
			})
		}
		for start := 0; ; start += listBatch {
			if ctx.Err() != nil {
				s.send(errorFrame(req, "cancelled", "cancelled"))
				return
			}
			end := start + listBatch
			if end > len(entries) {
				end = len(entries)
			}
			if start >= len(entries) {
				s.send(jsonFrame(frameListChunk, req, listChunk{Done: true}))
				return
			}
			if !s.send(jsonFrame(frameListChunk, req, listChunk{Entries: entries[start:end]})) {
				return
			}
		}
	}()
}

func (s *server) handleOpenRead(streamID uint32, payload []byte) {
	var r streamRequest
	if err := json.Unmarshal(payload, &r); err != nil {
		s.send(errorFrame(streamID, "bad_request", err.Error()))
		return
	}
	conn := s.getConn(r.ConnID)
	if conn == nil {
		s.send(errorFrame(streamID, "no_connection", "connection not found"))
		return
	}
	file, err := conn.client.Open(r.Path)
	if err != nil {
		s.send(errorFrame(streamID, "open_failed", err.Error()))
		return
	}
	var size int64
	if info, statErr := file.Stat(); statErr == nil {
		size = info.Size()
	}
	rs := &readStream{
		connID:  r.ConnID,
		file:    file,
		credits: make(chan struct{}, maxCredits),
		done:    make(chan struct{}),
	}
	for i := 0; i < initialCredits; i++ {
		rs.credits <- struct{}{}
	}
	s.mu.Lock()
	if _, exists := s.readers[streamID]; exists {
		s.mu.Unlock()
		_ = file.Close()
		s.send(errorFrame(streamID, "duplicate_stream", "stream id in use"))
		return
	}
	s.readers[streamID] = rs
	s.mu.Unlock()
	s.send(jsonFrame(frameOpenReadReply, streamID, openReadReply{Size: size}))
	s.wg.Add(1)
	go func() {
		defer s.wg.Done()
		defer s.removeReader(streamID, rs)
		for {
			select {
			case <-rs.done:
				return
			case <-s.ctx.Done():
				return
			case _, ok := <-rs.credits:
				if !ok {
					return
				}
				buf := make([]byte, chunkSize)
				n, readErr := file.Read(buf)
				flags := byte(0)
				if errors.Is(readErr, io.EOF) {
					flags = 1
				}
				if n > 0 || flags != 0 {
					if !s.send(frame{typ: frameReadChunk, req: streamID, payload: encodeTransferChunk(flags, buf[:n])}) {
						return
					}
				}
				if errors.Is(readErr, io.EOF) {
					return
				}
				if readErr != nil {
					s.send(errorFrame(streamID, "read_failed", readErr.Error()))
					return
				}
			}
		}
	}()
}

func (s *server) removeReader(streamID uint32, rs *readStream) {
	s.mu.Lock()
	if s.readers[streamID] == rs {
		delete(s.readers, streamID)
	}
	s.mu.Unlock()
	rs.stop()
}

func (s *server) handleOpenWrite(streamID uint32, payload []byte) {
	var r streamRequest
	if err := json.Unmarshal(payload, &r); err != nil {
		s.send(errorFrame(streamID, "bad_request", err.Error()))
		return
	}
	conn := s.getConn(r.ConnID)
	if conn == nil {
		s.send(errorFrame(streamID, "no_connection", "connection not found"))
		return
	}
	file, err := conn.client.Create(r.Path)
	if err != nil {
		s.send(errorFrame(streamID, "open_failed", err.Error()))
		return
	}
	ws := &writeStream{
		connID: r.ConnID,
		file:   file,
		chunks: make(chan writeChunk, initialCredits),
		done:   make(chan struct{}),
	}
	s.mu.Lock()
	if _, exists := s.writers[streamID]; exists {
		s.mu.Unlock()
		_ = file.Close()
		s.send(errorFrame(streamID, "duplicate_stream", "stream id in use"))
		return
	}
	s.writers[streamID] = ws
	s.mu.Unlock()
	s.send(jsonFrame(frameOpenWriteReply, streamID, struct{}{}))
	for i := 0; i < initialCredits; i++ {
		s.send(frame{typ: frameWriteCredit, req: streamID, payload: encodeCredit(1)})
	}
	s.wg.Add(1)
	go func() {
		defer s.wg.Done()
		defer s.removeWriter(streamID, ws)
		for {
			select {
			case <-ws.done:
				return
			case <-s.ctx.Done():
				return
			case c := <-ws.chunks:
				if len(c.data) > 0 {
					if _, err := ws.file.Write(c.data); err != nil {
						s.send(jsonFrame(frameStreamClosed, streamID, streamClosed{Error: err.Error()}))
						return
					}
				}
				if c.flags&1 != 0 {
					msg := streamClosed{}
					if err := ws.file.Close(); err != nil {
						msg.Error = err.Error()
					}
					s.send(jsonFrame(frameStreamClosed, streamID, msg))
					return
				}
				s.send(frame{typ: frameWriteCredit, req: streamID, payload: encodeCredit(1)})
			}
		}
	}()
}

func (s *server) removeWriter(streamID uint32, ws *writeStream) {
	s.mu.Lock()
	if s.writers[streamID] == ws {
		delete(s.writers, streamID)
	}
	s.mu.Unlock()
	ws.stop()
}

func (s *server) handleWriteChunk(f frame) {
	flags, data, err := decodeTransferChunk(f.payload)
	if err != nil {
		s.send(errorFrame(f.req, "bad_request", err.Error()))
		return
	}
	s.mu.Lock()
	ws := s.writers[f.req]
	s.mu.Unlock()
	if ws == nil {
		s.send(errorFrame(f.req, "no_stream", "write stream closed"))
		return
	}
	select {
	case ws.chunks <- writeChunk{flags: flags, data: data}:
	case <-ws.done:
	case <-s.ctx.Done():
	}
}

func (s *server) handleCloseStream(streamID uint32) {
	s.mu.Lock()
	rs := s.readers[streamID]
	delete(s.readers, streamID)
	ws := s.writers[streamID]
	delete(s.writers, streamID)
	s.mu.Unlock()
	if rs != nil {
		rs.stop()
	}
	if ws != nil {
		ws.stop()
	}
	s.send(jsonFrame(frameStreamClosed, streamID, streamClosed{}))
}

func (s *server) dropConn(id uint32) {
	s.mu.Lock()
	conn := s.conns[id]
	delete(s.conns, id)
	var readers []*readStream
	for sid, rs := range s.readers {
		if rs.connID == id {
			delete(s.readers, sid)
			readers = append(readers, rs)
		}
	}
	var writers []*writeStream
	for sid, ws := range s.writers {
		if ws.connID == id {
			delete(s.writers, sid)
			writers = append(writers, ws)
		}
	}
	s.mu.Unlock()
	for _, rs := range readers {
		rs.stop()
	}
	for _, ws := range writers {
		ws.stop()
	}
	if conn != nil {
		_ = conn.client.Close()
		_ = conn.ssh.Close()
	}
}

func (s *server) closeAll() {
	s.stop()
	s.mu.Lock()
	conns := s.conns
	readers := s.readers
	writers := s.writers
	s.conns = make(map[uint32]*sftpConn)
	s.readers = make(map[uint32]*readStream)
	s.writers = make(map[uint32]*writeStream)
	s.mu.Unlock()
	for _, rs := range readers {
		rs.stop()
	}
	for _, ws := range writers {
		ws.stop()
	}
	for _, c := range conns {
		_ = c.client.Close()
		_ = c.ssh.Close()
	}
}
