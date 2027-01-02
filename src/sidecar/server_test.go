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
	"bytes"
	"context"
	"crypto/ed25519"
	"crypto/rand"
	"encoding/base64"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"github.com/Microsoft/go-winio"
	"github.com/pkg/sftp"
	"golang.org/x/crypto/ssh"
)

var pipeSeq atomic.Uint32

func uniquePipe() string {
	return fmt.Sprintf("FileDeckSidecarTest-%d-%d-%d", os.Getpid(), time.Now().UnixNano(), pipeSeq.Add(1))
}

func listenTestPipe(t *testing.T) (string, net.Listener) {
	t.Helper()
	sddl, err := currentUserSDDL()
	if err != nil {
		t.Fatal(err)
	}
	name := uniquePipe()
	ln, err := winio.ListenPipe(`\\.\pipe\`+name, &winio.PipeConfig{SecurityDescriptor: sddl})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = ln.Close() })
	return name, ln
}

// startSFTPTestServer 起一个仅用于测试的 ssh+sftp 服务，返回端口与根目录。
func startSFTPTestServer(t *testing.T) (int, string) {
	t.Helper()
	root := t.TempDir()
	_, priv, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	signer, err := ssh.NewSignerFromKey(priv)
	if err != nil {
		t.Fatal(err)
	}
	cfg := &ssh.ServerConfig{
		PasswordCallback: func(c ssh.ConnMetadata, pass []byte) (*ssh.Permissions, error) {
			if c.User() == "tester" && string(pass) == "secret" {
				return nil, nil
			}
			return nil, errors.New("denied")
		},
	}
	cfg.AddHostKey(signer)
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = ln.Close() })
	go func() {
		for {
			raw, err := ln.Accept()
			if err != nil {
				return
			}
			go serveSFTPTestConn(raw, cfg, root)
		}
	}()
	return ln.Addr().(*net.TCPAddr).Port, root
}

func serveSFTPTestConn(raw net.Conn, cfg *ssh.ServerConfig, root string) {
	_, chans, reqs, err := ssh.NewServerConn(raw, cfg)
	if err != nil {
		_ = raw.Close()
		return
	}
	go func() {
		for req := range reqs {
			if req.WantReply {
				_ = req.Reply(false, nil)
			}
		}
	}()
	for nc := range chans {
		if nc.ChannelType() != "session" {
			_ = nc.Reject(ssh.UnknownChannelType, "session only")
			continue
		}
		ch, requests, err := nc.Accept()
		if err != nil {
			continue
		}
		go func(ch ssh.Channel, requests <-chan *ssh.Request) {
			for req := range requests {
				if req.Type == "subsystem" && len(req.Payload) >= 4 && string(req.Payload[4:]) == "sftp" {
					_ = req.Reply(true, nil)
					srv, err := sftp.NewServer(ch, sftp.WithServerWorkingDirectory(root))
					if err == nil {
						_ = srv.Serve()
					}
					_ = ch.Close()
					continue
				}
				if req.WantReply {
					_ = req.Reply(false, nil)
				}
			}
		}(ch, requests)
	}
}

type testClient struct {
	t    *testing.T
	conn io.ReadWriteCloser
	seq  uint32
	in   chan frame
}

func (c *testClient) send(f frame) {
	c.t.Helper()
	if err := writeFrame(c.conn, f); err != nil {
		c.t.Fatalf("write frame: %v", err)
	}
}

func (c *testClient) recv(timeout time.Duration) frame {
	c.t.Helper()
	select {
	case f, ok := <-c.in:
		if !ok {
			c.t.Fatalf("pipe closed while waiting for frame")
		}
		return f
	case <-time.After(timeout):
		c.t.Fatalf("timed out waiting for frame")
	}
	return frame{}
}

func (c *testClient) tryRecv(timeout time.Duration) (frame, bool) {
	select {
	case f, ok := <-c.in:
		return f, ok
	case <-time.After(timeout):
		return frame{}, false
	}
}

func (c *testClient) hello() {
	c.t.Helper()
	payload := make([]byte, 8)
	binary.LittleEndian.PutUint32(payload[0:4], protoVersion)
	binary.LittleEndian.PutUint32(payload[4:8], maxFrameSize)
	c.send(frame{typ: frameHello, payload: payload})
	welcome := c.recv(3 * time.Second)
	if welcome.typ != frameWelcome || len(welcome.payload) != 8 {
		c.t.Fatalf("expected welcome, got type %d", welcome.typ)
	}
}

func (c *testClient) nextReq() uint32 {
	c.seq++
	return c.seq
}

func dialPipeClient(t *testing.T, name string) *testClient {
	t.Helper()
	conn, err := winio.DialPipe(`\\.\pipe\`+name, nil)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = conn.Close() })
	cli := &testClient{t: t, conn: conn, in: make(chan frame, 16)}
	go func() {
		defer close(cli.in)
		for {
			f, err := readFrame(conn)
			if err != nil {
				return
			}
			cli.in <- f
		}
	}()
	return cli
}

func assertErrorFrame(t *testing.T, f frame, code string) {
	t.Helper()
	if f.typ != frameError {
		t.Fatalf("expected error frame %q, got type %d", code, f.typ)
	}
	var pe protoError
	if err := json.Unmarshal(f.payload, &pe); err != nil {
		t.Fatal(err)
	}
	if pe.Code != code {
		t.Fatalf("expected error code %q, got %q (%s)", code, pe.Code, pe.Message)
	}
}

func TestHandshakeAndVersionMismatch(t *testing.T) {
	name, ln := listenTestPipe(t)
	go func() {
		conn, err := ln.Accept()
		if err == nil {
			_ = newServer(conn).serve()
		}
	}()
	cli := dialPipeClient(t, name)
	cli.hello()

	// 第二个连接发错误版本号。
	name2, ln2 := listenTestPipe(t)
	go func() {
		conn, err := ln2.Accept()
		if err == nil {
			_ = newServer(conn).serve()
		}
	}()
	bad := dialPipeClient(t, name2)
	payload := make([]byte, 8)
	binary.LittleEndian.PutUint32(payload[0:4], protoVersion+9)
	binary.LittleEndian.PutUint32(payload[4:8], maxFrameSize)
	bad.send(frame{typ: frameHello, req: 7, payload: payload})
	f := bad.recv(3 * time.Second)
	assertErrorFrame(t, f, "version_mismatch")
	if f.req != 7 {
		t.Fatalf("error req = %d, want 7", f.req)
	}
}

func TestEndToEndSFTP(t *testing.T) {
	port, root := startSFTPTestServer(t)
	if err := os.MkdirAll(filepath.Join(root, "sub"), 0o755); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 300; i++ {
		p := filepath.Join(root, "bulk", fmt.Sprintf("f%03d.txt", i))
		if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(p, []byte("x"), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	big := bytes.Repeat([]byte("0123456789abcdef"), 96*1024) // 1.5 MB，约 6 个分块
	if err := os.WriteFile(filepath.Join(root, "big.bin"), big, 0o644); err != nil {
		t.Fatal(err)
	}

	name, ln := listenTestPipe(t)
	go func() {
		conn, err := ln.Accept()
		if err == nil {
			_ = newServer(conn).serve()
		}
	}()
	cli := dialPipeClient(t, name)
	cli.hello()

	// 错误密码
	req := cli.nextReq()
	cli.send(jsonFrame(frameConnect, req, connectRequest{Host: "127.0.0.1", Port: port, User: "tester", Password: "wrong"}))
	f := cli.recv(10 * time.Second)
	if f.typ != frameError {
		t.Fatalf("expected connect error, got %d", f.typ)
	}

	// 正常连接
	connReq := cli.nextReq()
	cli.send(jsonFrame(frameConnect, connReq, connectRequest{Host: "127.0.0.1", Port: port, User: "tester", Password: "secret"}))
	f = cli.recv(10 * time.Second)
	if f.typ != frameConnected || f.req != connReq {
		t.Fatalf("expected connected, got %d (%s)", f.typ, f.payload)
	}
	var cr connectReply
	if err := json.Unmarshal(f.payload, &cr); err != nil {
		t.Fatal(err)
	}
	if cr.ConnID == 0 {
		t.Fatal("missing conn id")
	}

	// 分块列表：300 项应分成 256 + 44 两批再 done
	listReq := cli.nextReq()
	cli.send(jsonFrame(frameList, listReq, listRequest{ConnID: cr.ConnID, Path: "bulk"}))
	total := 0
	batches := 0
	for {
		f = cli.recv(10 * time.Second)
		if f.typ == frameError {
			t.Fatalf("list error: %s", f.payload)
		}
		if f.typ != frameListChunk || f.req != listReq {
			t.Fatalf("unexpected frame %d", f.typ)
		}
		var chunk listChunk
		if err := json.Unmarshal(f.payload, &chunk); err != nil {
			t.Fatal(err)
		}
		if len(chunk.Entries) > listBatch {
			t.Fatalf("chunk too large: %d", len(chunk.Entries))
		}
		if len(chunk.Entries) > 0 {
			batches++
			for _, e := range chunk.Entries {
				if e.Dir || e.Name == "" {
					t.Fatalf("bad entry %+v", e)
				}
			}
			total += len(chunk.Entries)
		}
		if chunk.Done {
			break
		}
	}
	if total != 300 || batches != 2 {
		t.Fatalf("list total=%d batches=%d, want 300/2", total, batches)
	}

	// 不存在的目录
	listReq = cli.nextReq()
	cli.send(jsonFrame(frameList, listReq, listRequest{ConnID: cr.ConnID, Path: "missing-dir"}))
	assertErrorFrame(t, cli.recv(10*time.Second), "list_failed")

	// 不存在的连接
	listReq = cli.nextReq()
	cli.send(jsonFrame(frameList, listReq, listRequest{ConnID: 9999, Path: "."}))
	assertErrorFrame(t, cli.recv(10*time.Second), "no_connection")

	// 流式读 + 信用背压
	streamID := uint32(100)
	cli.send(jsonFrame(frameOpenRead, streamID, streamRequest{ConnID: cr.ConnID, Path: "big.bin"}))
	f = cli.recv(10 * time.Second)
	if f.typ != frameOpenReadReply {
		t.Fatalf("expected openReadReply, got %d (%s)", f.typ, f.payload)
	}
	var or openReadReply
	if err := json.Unmarshal(f.payload, &or); err != nil || or.Size != int64(len(big)) {
		t.Fatalf("openReadReply size=%d err=%v", or.Size, err)
	}
	var got []byte
	eofSeen := false
	appendChunk := func(fr frame) {
		t.Helper()
		if fr.typ == frameError {
			t.Fatalf("read error: %s", fr.payload)
		}
		if fr.typ != frameReadChunk || fr.req != streamID {
			t.Fatalf("expected read chunk, got %d", fr.typ)
		}
		flags, data, err := decodeTransferChunk(fr.payload)
		if err != nil || len(data) > chunkSize {
			t.Fatalf("bad chunk len=%d err=%v", len(data), err)
		}
		got = append(got, data...)
		if flags&1 != 0 {
			eofSeen = true
		}
	}
	// 初始 4 个信用读完后不补信用：应恰好收到 4 块且没有第 5 块（背压生效）。
	for i := 0; i < initialCredits; i++ {
		appendChunk(cli.recv(10 * time.Second))
	}
	if eofSeen || len(got) == 0 {
		t.Fatalf("initial chunks should be pending without EOF; eof=%v len=%d", eofSeen, len(got))
	}
	if extra, ok := cli.tryRecv(350 * time.Millisecond); ok {
		t.Fatalf("received frame %d without credit", extra.typ)
	}
	for !eofSeen {
		cli.send(frame{typ: frameReadCredit, req: streamID, payload: encodeCredit(1)})
		appendChunk(cli.recv(10 * time.Second))
	}
	if !bytes.Equal(got, big) {
		t.Fatalf("read data mismatch: got %d bytes", len(got))
	}

	// 流式写
	writeID := uint32(200)
	cli.send(jsonFrame(frameOpenWrite, writeID, streamRequest{ConnID: cr.ConnID, Path: "sub/upload.txt"}))
	f = cli.recv(10 * time.Second)
	if f.typ != frameOpenWriteReply {
		t.Fatalf("expected openWriteReply, got %d (%s)", f.typ, f.payload)
	}
	payloadText := bytes.Repeat([]byte("hello-sidecar-"), 50*1024) // 700 KB
	credits := 0
	for credits < initialCredits {
		f = cli.recv(10 * time.Second)
		if f.typ != frameWriteCredit {
			t.Fatalf("expected write credit, got %d", f.typ)
		}
		n, err := decodeCredit(f.payload)
		if err != nil || n != 1 {
			t.Fatalf("bad credit %d err=%v", n, err)
		}
		credits++
	}
	closed := false
	written := 0
	for i := 0; i < len(payloadText); {
		for credits == 0 && !closed {
			f = cli.recv(10 * time.Second)
			if f.typ == frameStreamClosed {
				var sc streamClosed
				_ = json.Unmarshal(f.payload, &sc)
				if sc.Error != "" {
					t.Fatalf("write closed with error: %s", sc.Error)
				}
				closed = true
				break
			}
			if f.typ != frameWriteCredit {
				t.Fatalf("expected write credit/closed, got %d", f.typ)
			}
			credits++
		}
		if closed {
			break
		}
		end := i + chunkSize
		if end > len(payloadText) {
			end = len(payloadText)
		}
		flags := byte(0)
		if end == len(payloadText) {
			flags = 1
		}
		cli.send(frame{typ: frameWriteChunk, req: writeID, payload: encodeTransferChunk(flags, payloadText[i:end])})
		written += end - i
		i = end
		credits--
	}
	for !closed {
		f = cli.recv(10 * time.Second)
		if f.typ == frameWriteCredit && f.req == writeID {
			continue
		}
		if f.typ != frameStreamClosed {
			t.Fatalf("expected stream closed, got %d", f.typ)
		}
		var sc streamClosed
		_ = json.Unmarshal(f.payload, &sc)
		if sc.Error != "" {
			t.Fatalf("write closed with error: %s", sc.Error)
		}
		closed = true
	}
	data, err := os.ReadFile(filepath.Join(root, "sub", "upload.txt"))
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(data, payloadText) {
		t.Fatalf("uploaded file mismatch: got %d bytes want %d", len(data), len(payloadText))
	}

	// 关闭流
	cli.send(frame{typ: frameCloseStream, req: streamID})
	f = cli.recv(5 * time.Second)
	if f.typ != frameStreamClosed || f.req != streamID {
		t.Fatalf("expected streamClosed for close, got %d", f.typ)
	}

	// 断开
	discReq := cli.nextReq()
	cli.send(jsonFrame(frameDisconnect, discReq, struct {
		ConnID uint32 `json:"connId"`
	}{cr.ConnID}))
	f = cli.recv(5 * time.Second)
	if f.typ != frameDisconnected || f.req != discReq {
		t.Fatalf("expected disconnected, got %d", f.typ)
	}
	listReq = cli.nextReq()
	cli.send(jsonFrame(frameList, listReq, listRequest{ConnID: cr.ConnID, Path: "."}))
	assertErrorFrame(t, cli.recv(5*time.Second), "no_connection")

	// 未知帧
	unknownReq := cli.nextReq()
	cli.send(frame{typ: 999, req: unknownReq})
	assertErrorFrame(t, cli.recv(5*time.Second), "unknown_frame")

	_ = cli.conn.Close()
}

func TestCancelList(t *testing.T) {
	port, root := startSFTPTestServer(t)
	for i := 0; i < 100; i++ {
		_ = os.WriteFile(filepath.Join(root, fmt.Sprintf("c%d", i)), []byte("y"), 0o644)
	}
	name, ln := listenTestPipe(t)
	go func() {
		conn, err := ln.Accept()
		if err == nil {
			_ = newServer(conn).serve()
		}
	}()
	cli := dialPipeClient(t, name)
	cli.hello()
	connReq := cli.nextReq()
	cli.send(jsonFrame(frameConnect, connReq, connectRequest{Host: "127.0.0.1", Port: port, User: "tester", Password: "secret"}))
	f := cli.recv(10 * time.Second)
	if f.typ != frameConnected {
		t.Fatalf("connect failed %d", f.typ)
	}
	var cr connectReply
	_ = json.Unmarshal(f.payload, &cr)
	// 取消一个不存在的请求不应影响后续。
	cancelReq := cli.nextReq()
	cli.send(jsonFrame(frameCancel, cancelReq, struct {
		Req uint32 `json:"reqId"`
	}{999}))
	listReq := cli.nextReq()
	cli.send(jsonFrame(frameList, listReq, listRequest{ConnID: cr.ConnID, Path: "."}))
	for {
		f = cli.recv(10 * time.Second)
		if f.typ == frameError {
			t.Fatalf("list error %s", f.payload)
		}
		var chunk listChunk
		_ = json.Unmarshal(f.payload, &chunk)
		if chunk.Done {
			break
		}
	}
}

func TestGitHubPublicAPI(t *testing.T) {
	oldBase := githubAPIBase
	defer func() { githubAPIBase = oldBase }()
	const sha = "0123456789abcdef0123456789abcdef01234567"
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if strings.Contains(r.URL.Path, "/contents") && r.URL.Query().Get("ref") != sha {
			t.Errorf("unversioned GitHub request: %s", r.URL)
		}
		switch r.URL.Path {
		case "/repos/acme/demo":
			_, _ = io.WriteString(w, `{"default_branch":"main"}`)
		case "/repos/acme/demo/commits/main":
			if r.Header.Get("Accept") != "application/vnd.github.sha" {
				t.Error("commit lookup should request the SHA only")
			}
			_, _ = io.WriteString(w, sha+"\n")
		case "/repos/acme/demo/contents":
			if r.Header.Get("Accept") != "application/vnd.github.object+json" {
				t.Error("contents request should support large files")
			}
			_, _ = io.WriteString(w, `{"type":"dir","entries":[{"name":"src","type":"dir","size":0},{"name":"README.md","type":"file","size":12}]}`)
		case "/repos/acme/demo/contents/src":
			_, _ = io.WriteString(w, `[{"name":"main.go","type":"file","size":17}]`)
		case "/repos/acme/demo/contents/src/main.go":
			if strings.Contains(r.Header.Get("Accept"), "raw") {
				_, _ = io.WriteString(w, "hello from GitHub")
			} else {
				_, _ = io.WriteString(w, `{"type":"file","encoding":"base64","content":"aGVsbG8gZnJvbSBHaXRIdWI=","size":17}`)
			}
		default:
			http.NotFound(w, r)
		}
	}))
	defer server.Close()
	githubAPIBase = server.URL

	ctx := context.Background()
	list, err := githubList(ctx, server.Client(), "github://acme/demo")
	if err != nil {
		t.Fatal(err)
	}
	if list.Path != "github://acme/demo@"+sha || len(list.Entries) != 2 || list.Detail == "" {
		t.Fatalf("unexpected GitHub list: %+v", list)
	}
	sub, err := githubList(ctx, server.Client(), "github://acme/demo@"+sha+"/src")
	if err != nil || len(sub.Entries) != 1 || sub.Entries[0].Name != "main.go" {
		t.Fatalf("unexpected GitHub subdirectory: %+v err=%v", sub, err)
	}
	file, err := githubList(ctx, server.Client(), sub.Path+"/main.go")
	if err != nil || file.Preview == nil || file.Preview.Text != "hello from GitHub" ||
		!file.Preview.Downloadable || file.Preview.Truncated || len(file.Entries) != 0 {
		t.Fatalf("GitHub preview: %+v err=%v", file.Preview, err)
	}
	var downloaded []byte
	eof := false
	err = githubDownload(ctx, server.Client(), "github://acme/demo@"+sha+"/src/main.go", func(chunk []byte) bool {
		flags, data, decodeErr := decodeTransferChunk(chunk)
		if decodeErr != nil {
			t.Errorf("decode GitHub download chunk: %v", decodeErr)
			return false
		}
		downloaded = append(downloaded, data...)
		eof = flags&1 != 0
		return true
	})
	if err != nil || !eof {
		t.Fatal(err)
	}
	if string(downloaded) != "hello from GitHub" {
		t.Fatalf("unexpected GitHub download: %q", downloaded)
	}
}

func TestGitHubPreviewAndErrors(t *testing.T) {
	const sha = "0123456789abcdef0123456789abcdef01234567"
	const root = "github://acme/demo@" + sha + "/"
	const special = "github://acme/demo@feature%2Fmain/%E4%B8%AD%C3%A9%2520%23.md"
	location, err := parseGitHubLocation(special)
	if err != nil || location.Ref != "feature/main" || location.Path != "中é%20#.md" || makeGitHubLocation(location) != special {
		t.Fatalf("GitHub path round trip: %+v, %v", location, err)
	}
	for _, value := range []string{"github://foo@bar/repo", root + "%2e%2e", root + "%2F", root + "%FF", root + "%00"} {
		if _, err := parseGitHubLocation(value); err == nil {
			t.Errorf("accepted invalid location %q", value)
		}
	}
	large := strings.Repeat("a", githubPreviewLimit-1) + "文档"
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path == "/repos/acme/demo/commits/feature/main" {
			_, _ = io.WriteString(w, sha)
			return
		}
		if r.URL.Query().Get("ref") != sha {
			t.Errorf("wrong ref: %v", r.URL)
		}
		switch strings.TrimPrefix(r.URL.Path, "/repos/acme/demo/contents/") {
		case "中é%20#.md":
			data := []byte("\ufeff中文\r\n# README")
			_ = json.NewEncoder(w).Encode(githubContent{Type: "file", Size: int64(len(data)), Encoding: "base64",
				Content: base64.StdEncoding.EncodeToString(data)})
		case "empty":
			_, _ = io.WriteString(w, `{"type":"file","size":0}`)
		case "binary":
			_, _ = io.WriteString(w, `{"type":"file","size":2,"encoding":"base64","content":"AAA="}`)
		case "invalid-utf8":
			_ = json.NewEncoder(w).Encode(githubContent{Type: "file", Size: githubPreviewLimit + 1, Encoding: "base64",
				Content: base64.StdEncoding.EncodeToString(bytes.Repeat([]byte{0x80}, githubPreviewLimit+1))})
		case "link":
			_, _ = io.WriteString(w, `{"type":"symlink","size":12}`)
		case "large":
			if strings.Contains(r.Header.Get("Accept"), "raw") {
				_, _ = io.WriteString(w, large)
			} else {
				_ = json.NewEncoder(w).Encode(githubContent{Type: "file", Size: int64(len(large)), Encoding: "none"})
			}
		case "limited":
			w.Header().Set("X-RateLimit-Remaining", "0")
			w.Header().Set("X-RateLimit-Reset", fmt.Sprint(time.Now().Add(time.Minute).Unix()))
			w.WriteHeader(http.StatusForbidden)
		case "interrupted":
			w.Header().Set("Content-Length", "256")
			_, _ = io.WriteString(w, "short")
		case "pointer":
			_, _ = io.WriteString(w, lfsHeader+"\n")
		default:
			http.NotFound(w, r)
		}
	}))
	defer server.Close()
	oldBase := githubAPIBase
	defer func() { githubAPIBase = oldBase }()
	githubAPIBase = server.URL
	ctx := context.Background()
	get := func(path string) *githubPreview {
		t.Helper()
		reply, err := githubList(ctx, server.Client(), path)
		if err != nil || reply.Preview == nil || !strings.HasPrefix(reply.Path, root) {
			t.Fatalf("preview failed %s: %+v %v", path, reply, err)
		}
		return reply.Preview
	}
	if get(special).Text != "中文\r\n# README" || get(root+"empty").Notice == "" ||
		get(root+"binary").Notice == "" || get(root+"invalid-utf8").Notice == "" || get(root+"link").Downloadable {
		t.Fatal("GitHub file kind or BOM handling")
	}
	if p := get(root + "large"); !p.Truncated || p.Text != large[:githubPreviewLimit-1] || !p.Downloadable {
		t.Fatal("preview must end on a valid UTF-8 boundary")
	}
	for path, want := range map[string]string{"limited": "限流", "missing": "未找到"} {
		if _, err := githubList(ctx, server.Client(), root+path); err == nil || !strings.Contains(err.Error(), want) {
			t.Errorf("expected %q, got %v", want, err)
		}
	}
	for _, path := range []string{"interrupted", "pointer"} {
		err := githubDownload(ctx, server.Client(), root+path, func(chunk []byte) bool {
			if chunk[0]&1 != 0 {
				t.Errorf("unexpected completion for %s", path)
			}
			return true
		})
		if err == nil {
			t.Fatalf("expected failed download for %s", path)
		}
	}
}

func TestGitHubPipe(t *testing.T) {
	started := make(chan struct{})
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if strings.HasSuffix(r.URL.Path, "/pending") {
			close(started)
			<-r.Context().Done()
			return
		}
		if strings.HasSuffix(r.URL.Path, "/README") {
			_, _ = io.WriteString(w, `{"type":"file","size":2,"encoding":"base64","content":"b2s="}`)
			return
		}
		items := make([]githubContent, 1000)
		for i := range items {
			items[i] = githubContent{Name: fmt.Sprintf("file%d", i), Type: "file"}
		}
		_ = json.NewEncoder(w).Encode(items)
	}))
	oldBase := githubAPIBase
	githubAPIBase = server.URL
	t.Cleanup(func() {
		server.Close()
		githubAPIBase = oldBase
	})
	name, ln := listenTestPipe(t)
	go func() {
		conn, err := ln.Accept()
		if err == nil {
			_ = newServer(conn).serve()
		}
	}()
	cli := dialPipeClient(t, name)
	cli.hello()
	request := func(path string) uint32 {
		req := cli.nextReq()
		cli.send(jsonFrame(frameGitHubList, req, map[string]string{"location": "github://acme/demo@0123456789abcdef0123456789abcdef01234567" + path}))
		return req
	}
	req := request("/pending")
	select {
	case <-started:
	case <-time.After(3 * time.Second):
		t.Fatal("pending request did not reach HTTP server")
	}
	cli.send(jsonFrame(frameCancel, req, map[string]uint32{"reqId": req}))
	assertErrorFrame(t, cli.recv(3*time.Second), "cancelled")
	read := func(req uint32) githubListReply {
		t.Helper()
		f := cli.recv(3 * time.Second)
		var reply githubListReply
		if f.req != req || f.typ != frameGitHubListChunk || json.Unmarshal(f.payload, &reply) != nil {
			t.Fatalf("unexpected GitHub reply: %d/%d", f.req, f.typ)
		}
		return reply
	}
	req = request("")
	total := 0
	for {
		batch := read(req)
		if len(batch.Entries) > listBatch || !batch.Truncated {
			t.Fatal("unbounded batch or missing truncation warning")
		}
		total += len(batch.Entries)
		if batch.Done {
			break
		}
	}
	if total != 1000 {
		t.Fatalf("lost entries: %d", total)
	}
	if reply := read(request("/README")); !reply.Done || reply.Preview == nil || reply.Preview.Text != "ok" {
		t.Fatalf("unexpected preview on pipe: %+v", reply)
	}
}

func TestSDDLContainsCurrentUser(t *testing.T) {
	sddl, err := currentUserSDDL()
	if err != nil {
		t.Fatal(err)
	}
	if !strings.HasPrefix(sddl, "D:P(A;;GA;;;S-1-") {
		t.Fatalf("unexpected sddl %q", sddl)
	}
}
