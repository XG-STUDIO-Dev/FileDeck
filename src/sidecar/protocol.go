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
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
)

const (
	protoVersion   = 1
	maxFrameSize   = 1 << 20
	chunkSize      = 256 << 10
	initialCredits = 4
	maxCredits     = initialCredits * 2
	listBatch      = 256
)

const (
	frameHello = iota + 1
	frameWelcome
	frameConnect
	frameConnected
	frameList
	frameListChunk
	frameOpenRead
	frameOpenReadReply
	frameReadChunk
	frameReadCredit
	frameOpenWrite
	frameOpenWriteReply
	frameWriteChunk
	frameWriteCredit
	frameCloseStream
	frameStreamClosed
	frameCancel
	frameDisconnect
	frameDisconnected
	frameError
	frameGitHubList
	frameGitHubListChunk
	frameGitHubDownload
	frameGitHubDownloadChunk
)

type frame struct {
	typ     uint32
	req     uint32
	payload []byte
}

func readFrame(r io.Reader) (frame, error) {
	var hdr [12]byte
	if _, err := io.ReadFull(r, hdr[:]); err != nil {
		return frame{}, err
	}
	size := binary.LittleEndian.Uint32(hdr[0:4])
	if size > maxFrameSize {
		return frame{}, fmt.Errorf("frame too large: %d", size)
	}
	f := frame{
		typ: binary.LittleEndian.Uint32(hdr[4:8]),
		req: binary.LittleEndian.Uint32(hdr[8:12]),
	}
	if size > 0 {
		f.payload = make([]byte, size)
		if _, err := io.ReadFull(r, f.payload); err != nil {
			return frame{}, err
		}
	}
	return f, nil
}

func writeFrame(w io.Writer, f frame) error {
	if len(f.payload) > maxFrameSize {
		return errors.New("frame payload too large")
	}
	var hdr [12]byte
	binary.LittleEndian.PutUint32(hdr[0:4], uint32(len(f.payload)))
	binary.LittleEndian.PutUint32(hdr[4:8], f.typ)
	binary.LittleEndian.PutUint32(hdr[8:12], f.req)
	if _, err := w.Write(hdr[:]); err != nil {
		return err
	}
	if len(f.payload) > 0 {
		if _, err := w.Write(f.payload); err != nil {
			return err
		}
	}
	return nil
}

func jsonFrame(typ, req uint32, v any) frame {
	payload, err := json.Marshal(v)
	if err != nil {
		payload = []byte(`{}`)
	}
	return frame{typ: typ, req: req, payload: payload}
}

type protoError struct {
	Code    string `json:"code"`
	Message string `json:"message"`
}

func errorFrame(req uint32, code, message string) frame {
	return jsonFrame(frameError, req, protoError{Code: code, Message: message})
}

type connectRequest struct {
	Host       string `json:"host"`
	Port       int    `json:"port"`
	User       string `json:"user"`
	Password   string `json:"password,omitempty"`
	KeyPath    string `json:"keyPath,omitempty"`
	Passphrase string `json:"passphrase,omitempty"`
}

type connectReply struct {
	ConnID uint32 `json:"connId"`
	Home   string `json:"home"`
}

type listRequest struct {
	ConnID uint32 `json:"connId"`
	Path   string `json:"path"`
}

type listEntry struct {
	Name    string `json:"name"`
	Size    int64  `json:"size"`
	Mode    uint32 `json:"mode"`
	ModTime int64  `json:"modTime"`
	Dir     bool   `json:"dir"`
	Link    bool   `json:"link"`
}

type listChunk struct {
	Entries []listEntry `json:"entries"`
	Done    bool        `json:"done"`
}

type streamRequest struct {
	ConnID uint32 `json:"connId"`
	Path   string `json:"path"`
}

type openReadReply struct {
	Size int64 `json:"size"`
}

type streamClosed struct {
	Error string `json:"error,omitempty"`
}

func encodeTransferChunk(flags byte, data []byte) []byte {
	out := make([]byte, 1+len(data))
	out[0] = flags
	copy(out[1:], data)
	return out
}

func decodeTransferChunk(payload []byte) (byte, []byte, error) {
	if len(payload) < 1 {
		return 0, nil, errors.New("empty chunk")
	}
	return payload[0], payload[1:], nil
}

func encodeCredit(credit uint32) []byte {
	out := make([]byte, 4)
	binary.LittleEndian.PutUint32(out, credit)
	return out
}

func decodeCredit(payload []byte) (uint32, error) {
	if len(payload) != 4 {
		return 0, errors.New("bad credit frame")
	}
	return binary.LittleEndian.Uint32(payload), nil
}
