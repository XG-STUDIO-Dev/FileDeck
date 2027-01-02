// Copyright 2026 XGstudio
// SPDX-License-Identifier: Apache-2.0
//
// Portable (Qt-backed) renderer interface. The Windows build used Direct3D 11 /
// DirectWrite / DirectComposition; this implementation keeps the same public
// API and draws through QPainter into an ARGB image.

#pragma once

#include "xgui/Export.h"
#include "xgui/Types.h"
#include "xgui/DrawList.h"
#include "xgui/Materials/Material.h"
#include "xgui/ShadowTypes.h"

#include <QImage>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace xgui {

struct TextSpec {
    std::wstring family = L"Microsoft YaHei UI";
    float size = 14.f;
    int weight = 400;  // 400 regular / 600 semibold
    bool wrap = false;
    bool ellipsis = false;
    float lineHeight = 0.f;
    float letterSpacing = 0.f;
    int align = 0;
};

class Renderer {
public:
    Renderer();
    ~Renderer();

    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    bool InitWindow(void* native = nullptr, bool useComp = true);
    bool InitOffscreen(int pixelW, int pixelH, float dpi = 96.f);

    void Resize(int pixelW, int pixelH, float dpi);
    bool Ready() const;

    float Dpi() const;
    float Scale() const;
    Size PixelSize() const;
    Rect ClientRect() const;

    uint32_t AddText(const std::wstring& text, const TextSpec& spec, float maxWidth = 1e6f);
    bool HasFontFamily(const wchar_t* family) const;
    bool LoadFontFile(const std::wstring& path);
    const std::wstring& LoadedFontFamily() const;
    const std::wstring& FamilyOfFile(const std::wstring& path) const;
    bool IsPrivateFamily(const std::wstring& family) const;
    uint32_t AddShadow(const ShadowSpec& spec);

    static constexpr uint32_t kNoMaterial = 0xFFFFFFFFu;
    uint32_t AddMaterial(const MaterialSpec& spec);
    const MaterialSpec* MaterialOf(uint32_t id) const;

    void SetBackdrop(uint32_t material);
    uint32_t Backdrop() const;
    void SetBackdropActive(bool active);
    bool BackdropActive() const;
    void InvalidateMaterials();

    uint32_t AddImageFile(const std::wstring& path);
    uint32_t AddImagePixels(const void* bgra, int w, int h, int stride = 0);
    bool ImageSize(uint32_t handle, float* w, float* h) const;

    float ShadowPad(uint32_t spec) const;

    Rect TextBounds(uint32_t handle) const;
    uint32_t TextEpoch() const;
    float TextCaretX(uint32_t handle, int index) const;
    int TextIndexAt(uint32_t handle, float x) const;

    void Draw(const DrawList& list, const Rect& dirty);
    void Present();
    void InvalidateAll();

    bool SavePng(const wchar_t* path);
    bool ReadPixels(std::vector<uint8_t>* bgra, int* outW, int* outH) const;
    bool ReadBackBuffer(uint32_t index, std::vector<uint8_t>* bgra) const;
    uint32_t BackBufferCount() const;
    void SetVerifyPresent(bool on);

    struct Stats {
        uint32_t drawCalls = 0;
        uint32_t bakedShadows = 0;
        uint32_t dirtyRects = 0;
        double lastCpuMs = 0.0;
        double backdropMs = 0.0;
        double cmdsMs = 0.0;
        double preMs = 0.0;
        double endDrawMs = 0.0;
        uint32_t cmdsSkipped = 0;
        long lastHr = 0;
        uint64_t frames = 0;
    };
    const Stats& GetStats() const { return stats_; }
    void ResetFrameStats();

    // Linux host integration: the renderer draws into this image.
    const QImage& Image() const;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
    Stats stats_;
};

}
