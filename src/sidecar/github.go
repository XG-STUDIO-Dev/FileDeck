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
	"bufio"
	"bytes"
	"context"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"strconv"
	"strings"
	"time"
	"unicode/utf8"
)

var githubAPIBase = "https://api.github.com"

const githubPreviewLimit = 128 << 10
const lfsHeader = "version https://git-lfs.github.com/spec/v1"

type githubLocation struct {
	Owner string
	Repo  string
	Ref   string
	Path  string
}

type githubContent struct {
	Name      string `json:"name"`
	Type      string `json:"type"`
	Size      int64  `json:"size"`
	Encoding  string `json:"encoding"`
	Content   string `json:"content"`
	Submodule string `json:"submodule_git_url"`
}

type githubPreview struct {
	Size         int64  `json:"size"`
	Text         string `json:"text,omitempty"`
	Notice       string `json:"notice,omitempty"`
	Downloadable bool   `json:"downloadable"`
	Truncated    bool   `json:"truncated,omitempty"`
}

type githubListReply struct {
	Path      string         `json:"path"`
	Entries   []listEntry    `json:"entries"`
	Detail    string         `json:"detail"`
	Done      bool           `json:"done"`
	Truncated bool           `json:"truncated"`
	Preview   *githubPreview `json:"preview,omitempty"`
}

func decodeGitHubPart(value string) (string, error) {
	part, err := url.PathUnescape(value)
	if err != nil || part == "" || part == "." || part == ".." || !utf8.ValidString(part) || strings.ContainsRune(part, 0) {
		return "", errors.New("GitHub：路径格式无效")
	}
	return part, nil
}

func encodeGitHubPart(value string) string {
	return strings.ReplaceAll(url.QueryEscape(value), "+", "%20")
}

func parseGitHubLocation(value string) (githubLocation, error) {
	if !strings.HasPrefix(value, "github://") {
		return githubLocation{}, errors.New("invalid GitHub location")
	}
	ownerPart, rest, _ := strings.Cut(strings.TrimPrefix(value, "github://"), "/")
	repoPart, pathPart, _ := strings.Cut(rest, "/")
	repoPart, rawRef, hasRef := strings.Cut(repoPart, "@")
	owner, ownerErr := decodeGitHubPart(ownerPart)
	repo, repoErr := decodeGitHubPart(repoPart)
	if ownerErr != nil || repoErr != nil || strings.ContainsAny(owner+repo, "/\\?#@:") {
		return githubLocation{}, errors.New("invalid GitHub repository")
	}
	var ref string
	if hasRef {
		var err error
		ref, err = decodeGitHubPart(rawRef)
		if err != nil {
			return githubLocation{}, err
		}
	}
	parts := make([]string, 0)
	for _, raw := range strings.Split(pathPart, "/") {
		if raw == "" {
			continue
		}
		part, err := decodeGitHubPart(raw)
		if err != nil || strings.Contains(part, "/") {
			return githubLocation{}, errors.New("GitHub：路径段无效")
		}
		parts = append(parts, part)
	}
	return githubLocation{Owner: owner, Repo: repo, Ref: ref, Path: strings.Join(parts, "/")}, nil
}

func makeGitHubLocation(location githubLocation) string {
	out := "github://" + encodeGitHubPart(location.Owner) + "/" + encodeGitHubPart(location.Repo)
	if location.Ref != "" {
		out += "@" + encodeGitHubPart(location.Ref)
	}
	for _, part := range strings.Split(location.Path, "/") {
		if part != "" {
			out += "/" + encodeGitHubPart(part)
		}
	}
	return out
}

func githubURL(location githubLocation, suffix string) string {
	base := githubAPIBase + "/repos/" + url.PathEscape(location.Owner) + "/" + url.PathEscape(location.Repo)
	if suffix != "" {
		base += "/" + strings.TrimPrefix(suffix, "/")
	}
	return base
}

func githubPathURL(location githubLocation) string {
	base := githubURL(location, "contents")
	for _, part := range strings.Split(location.Path, "/") {
		if part != "" {
			base += "/" + url.PathEscape(part)
		}
	}
	return base
}

func githubRequest(ctx context.Context, client *http.Client, method, endpoint string, query url.Values, accept string) (*http.Response, error) {
	if len(query) > 0 {
		endpoint += "?" + query.Encode()
	}
	req, err := http.NewRequestWithContext(ctx, method, endpoint, nil)
	if err != nil {
		return nil, err
	}
	req.Header.Set("User-Agent", "XGStudio-Anvil-FileDeck")
	req.Header.Set("Accept", accept)
	resp, err := client.Do(req)
	if err != nil {
		return nil, err
	}
	if resp.StatusCode >= 200 && resp.StatusCode < 300 {
		return resp, nil
	}
	defer resp.Body.Close()
	body, _ := io.ReadAll(io.LimitReader(resp.Body, 64<<10))
	var api struct {
		Message string `json:"message"`
	}
	_ = json.Unmarshal(body, &api)
	message := api.Message
	if message == "" {
		message = strings.TrimSpace(string(body))
	}
	if message == "" {
		message = http.StatusText(resp.StatusCode)
	}
	if resp.StatusCode == http.StatusNotFound {
		message = "未找到公开仓库、版本或路径，请检查地址"
	}
	if resp.StatusCode == http.StatusTooManyRequests || (resp.StatusCode == http.StatusForbidden && resp.Header.Get("X-RateLimit-Remaining") == "0") {
		reset := resp.Header.Get("X-RateLimit-Reset")
		if unix, err := strconv.ParseInt(reset, 10, 64); err == nil {
			wait := time.Until(time.Unix(unix, 0)).Round(time.Second)
			if wait < 0 {
				wait = 0
			}
			message = fmt.Sprintf("API 已限流，请约 %s 后重试", wait)
		} else {
			message = "API 已限流，请稍后重试"
		}
	}
	return nil, fmt.Errorf("GitHub：%s", message)
}

func githubResolve(ctx context.Context, client *http.Client, location githubLocation) (githubLocation, error) {
	if len(location.Ref) == 40 {
		if _, err := hex.DecodeString(location.Ref); err == nil {
			return location, nil
		}
	}
	if location.Ref == "" {
		resp, err := githubRequest(ctx, client, http.MethodGet, githubURL(location, ""), nil, "application/vnd.github+json")
		if err != nil {
			return githubLocation{}, err
		}
		var repo struct {
			DefaultBranch string `json:"default_branch"`
		}
		err = json.NewDecoder(io.LimitReader(resp.Body, 1<<20)).Decode(&repo)
		resp.Body.Close()
		if err != nil {
			return githubLocation{}, err
		}
		location.Ref = repo.DefaultBranch
		if location.Ref == "" {
			return githubLocation{}, errors.New("GitHub：找不到默认分支")
		}
	}
	refURL := githubURL(location, "commits/"+url.PathEscape(location.Ref))
	// 只取提交 ID，避免为打开目录下载整个提交的文件列表和补丁。
	resp, err := githubRequest(ctx, client, http.MethodGet, refURL, nil, "application/vnd.github.sha")
	if err != nil {
		return githubLocation{}, err
	}
	body, err := io.ReadAll(io.LimitReader(resp.Body, 64))
	resp.Body.Close()
	if err != nil {
		return githubLocation{}, err
	}
	sha := strings.TrimSpace(string(body))
	if _, err := hex.DecodeString(sha); err != nil || len(sha) != 40 {
		return githubLocation{}, errors.New("GitHub：找不到所选版本")
	}
	location.Ref = sha
	return location, nil
}

func githubFilePreview(ctx context.Context, client *http.Client, location githubLocation, file githubContent) (*githubPreview, error) {
	p := &githubPreview{Size: file.Size}
	if file.Type == "symlink" || file.Type == "submodule" || file.Submodule != "" {
		p.Notice = "暂不支持符号链接或子模块"
		return p, nil
	}
	if file.Type != "file" || location.Path == "" || file.Size < 0 {
		return nil, errors.New("GitHub：文件响应无效")
	}
	p.Downloadable = true
	if file.Size == 0 {
		p.Notice = "此文件为空"
		return p, nil
	}
	var src io.Reader
	switch file.Encoding {
	case "base64":
		src = base64.NewDecoder(base64.StdEncoding, strings.NewReader(file.Content))
	case "none":
		// Contents API 对大文件只给元数据；只读出预览需要的前缀。
		resp, err := githubRequest(ctx, client, http.MethodGet, githubPathURL(location),
			url.Values{"ref": {location.Ref}}, "application/vnd.github.raw+json")
		if err != nil {
			return nil, err
		}
		defer resp.Body.Close()
		src = resp.Body
	default:
		return nil, errors.New("GitHub：无法解析文件编码")
	}
	data, err := io.ReadAll(io.LimitReader(src, githubPreviewLimit+1))
	if err != nil {
		return nil, err
	}
	if int64(len(data)) < min(file.Size, githubPreviewLimit+1) {
		return nil, errors.New("GitHub：文件传输不完整")
	}
	if len(data) > githubPreviewLimit {
		p.Truncated = true
		data = data[:githubPreviewLimit]
		// 只裁掉末尾确实被截断的 UTF-8 字符，保留非法字节用于识别二进制数据。
		start := len(data) - 1
		for start > len(data)-utf8.UTFMax && !utf8.RuneStart(data[start]) {
			start--
		}
		if !utf8.FullRune(data[start:]) {
			data = data[:start]
		}
	}
	data = bytes.TrimPrefix(data, []byte("\xef\xbb\xbf"))
	if !utf8.Valid(data) || bytes.IndexByte(data, 0) >= 0 {
		p.Notice = "二进制或非 UTF-8 文件，请下载后查看"
	} else if bytes.HasPrefix(data, []byte(lfsHeader)) {
		p.Notice = "Git LFS 指针，暂不支持下载原文件"
		p.Downloadable = false
	} else {
		p.Text = string(data)
	}
	return p, nil
}

func githubList(ctx context.Context, client *http.Client, value string) (githubListReply, error) {
	location, err := parseGitHubLocation(value)
	if err != nil {
		return githubListReply{}, err
	}
	location, err = githubResolve(ctx, client, location)
	if err != nil {
		return githubListReply{}, err
	}
	query := url.Values{"ref": []string{location.Ref}}
	// 超过 1 MiB 的文件需要 object 媒体类型才能取得大小和 encoding=none。
	resp, err := githubRequest(ctx, client, http.MethodGet, githubPathURL(location), query, "application/vnd.github.object+json")
	if err != nil {
		return githubListReply{}, err
	}
	defer resp.Body.Close()
	const maxContents = 16 << 20
	body, err := io.ReadAll(io.LimitReader(resp.Body, maxContents+1))
	if err != nil {
		return githubListReply{}, err
	}
	if len(body) > maxContents {
		return githubListReply{}, errors.New("GitHub：目录响应过大")
	}
	reply := githubListReply{
		Path:   makeGitHubLocation(location),
		Done:   true,
		Detail: fmt.Sprintf("GitHub 只读 · %s/%s · %s", location.Owner, location.Repo, location.Ref[:7]),
	}
	body = bytes.TrimSpace(body)
	var entries []githubContent
	if len(body) > 0 && body[0] == '{' {
		var item struct {
			githubContent
			Entries []githubContent `json:"entries"`
		}
		if err := json.Unmarshal(body, &item); err != nil {
			return githubListReply{}, errors.New("GitHub：内容响应无法解析")
		}
		if item.Type != "dir" && item.Entries == nil {
			reply.Preview, err = githubFilePreview(ctx, client, location, item.githubContent)
			return reply, err
		}
		entries = item.Entries
	} else if err := json.Unmarshal(body, &entries); err != nil {
		return githubListReply{}, errors.New("GitHub：目录响应无法解析")
	}
	if entries == nil {
		return githubListReply{}, errors.New("GitHub：目录响应无法解析")
	}
	reply.Truncated = len(entries) >= 1000
	reply.Entries = make([]listEntry, 0, len(entries))
	for _, entry := range entries {
		if entry.Name == "" || entry.Name == "." || entry.Name == ".." || strings.ContainsAny(entry.Name, "/\x00") {
			continue
		}
		reply.Entries = append(reply.Entries, listEntry{
			Name: entry.Name,
			Size: entry.Size,
			Dir:  entry.Type == "dir",
			Link: entry.Type == "symlink" || entry.Type == "submodule" || entry.Submodule != "",
		})
	}
	return reply, nil
}

func githubDownload(ctx context.Context, client *http.Client, value string, send func([]byte) bool) error {
	location, err := parseGitHubLocation(value)
	if err != nil {
		return err
	}
	if location.Path == "" {
		return errors.New("GitHub：仓库根目录不能下载")
	}
	location, err = githubResolve(ctx, client, location)
	if err != nil {
		return err
	}
	query := url.Values{"ref": []string{location.Ref}}
	resp, err := githubRequest(ctx, client, http.MethodGet, githubPathURL(location), query, "application/vnd.github.raw+json")
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	reader := bufio.NewReader(resp.Body)
	prefix, err := reader.Peek(len(lfsHeader))
	if err != nil && !errors.Is(err, io.EOF) {
		return err
	}
	if string(prefix) == lfsHeader {
		return errors.New("GitHub：暂不支持下载 Git LFS 指针")
	}
	buf := make([]byte, chunkSize)
	for {
		n, readErr := reader.Read(buf)
		if n > 0 && !send(encodeTransferChunk(0, buf[:n])) {
			return context.Canceled
		}
		if errors.Is(readErr, io.EOF) {
			if send(encodeTransferChunk(1, nil)) {
				return nil
			}
			return context.Canceled
		}
		if readErr != nil {
			return readErr
		}
		if err := ctx.Err(); err != nil {
			return err
		}
	}
}
