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
	"log"
	"os"

	"github.com/Microsoft/go-winio"
	"golang.org/x/sys/windows"
)

func currentUserSDDL() (string, error) {
	user, err := windows.GetCurrentProcessToken().GetTokenUser()
	if err != nil {
		return "", err
	}
	// 仅当前用户可完全访问；D:P 丢弃继承来的 ACE。
	return "D:P(A;;GA;;;" + user.User.Sid.String() + ")", nil
}

func main() {
	pipe := flag.String("pipe", "", "named pipe name without the \\\\.\\pipe\\ prefix")
	logPath := flag.String("log", "", "optional log file path")
	flag.Parse()
	if *pipe == "" {
		os.Exit(2)
	}
	if *logPath != "" {
		if file, err := os.OpenFile(*logPath, os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0o600); err == nil {
			defer file.Close()
			log.SetOutput(file)
		}
	}
	sddl, err := currentUserSDDL()
	if err != nil {
		log.Print(err)
		os.Exit(3)
	}
	listener, err := winio.ListenPipe(`\\.\pipe\`+*pipe, &winio.PipeConfig{
		SecurityDescriptor: sddl,
		InputBufferSize:    128 << 10,
		OutputBufferSize:   128 << 10,
	})
	if err != nil {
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
}
