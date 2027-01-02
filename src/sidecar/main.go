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
	"flag"
	"fmt"
	"log"
	"net"
	"os"
	"path/filepath"
)

func defaultSocketPath() string {
	if dir := os.Getenv("XDG_RUNTIME_DIR"); dir != "" {
		return filepath.Join(dir, "filedeck-sidecar.sock")
	}
	return fmt.Sprintf("/tmp/filedeck-sidecar-%d.sock", os.Getuid())
}

func main() {
	socketPath := flag.String("socket", "", "unix socket path (default $XDG_RUNTIME_DIR/filedeck-sidecar.sock)")
	logPath := flag.String("log", "", "optional log file path")
	flag.Parse()
	path := *socketPath
	if path == "" {
		path = defaultSocketPath()
	}
	if *logPath != "" {
		if file, err := os.OpenFile(*logPath, os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0o600); err == nil {
			defer file.Close()
			log.SetOutput(file)
		}
	}
	// Remove a stale socket left by a previous instance.
	if err := os.Remove(path); err != nil && !os.IsNotExist(err) {
		log.Print(err)
		os.Exit(3)
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o700); err != nil {
		log.Print(err)
		os.Exit(3)
	}
	listener, err := net.Listen("unix", path)
	if err != nil {
		log.Print(err)
		os.Exit(4)
	}
	defer func() {
		_ = listener.Close()
		_ = os.Remove(path)
	}()
	if err := os.Chmod(path, 0o600); err != nil {
		log.Print(err)
		os.Exit(4)
	}
	conn, err := listener.Accept()
	if err != nil {
		log.Print(err)
		os.Exit(5)
	}
	_ = listener.Close()
	srv := newServer(conn)
	if err := srv.serve(); err != nil {
		log.Print(err)
	}
	_ = conn.Close()
}
