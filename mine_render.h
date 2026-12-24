// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_MINE_RENDER_H
#define TESMIO_MINE_RENDER_H

struct TsmHost;

struct MineRenderConfig
{
    int hookEnabled;          // the collector's mine_history flag
    int renderEnabled;        // [features] mine_render
    int tooltipsEnabled;      // [features] mine_tooltips
    int interactionEnabled;   // [features] mine_interaction
    unsigned panelRva;        // [mine] panel_rva, default 0x7C4190
    unsigned mineType;        // [mine] type, default 7 (typeDesc+0x368)
    unsigned depositTypeOffset;   // [mine] deposit_type, default 0x368
    unsigned depositMask;     // allowed (1u << depositType) bits
    const unsigned char* expect;  // version-pinned prologue
    unsigned expectLength;
};

struct MineRenderHealth
{
    int configured;
    int installed;
    int renderEnabled;
    int interactionEnabled;
    int alreadyHooked;        // 1 = the builder was redirected by another plugin
    int canaryTripped;
    unsigned long renderThreadId;
    unsigned long long hookCalls;
    unsigned long long panelsDrawn;
    unsigned long long renderFaults;
    unsigned long long typeRejects;      // subject was not an ore/gravel mine
};

void MineRenderInit(const TsmHost* host, unsigned char* exeBase,
                    void* printLeftUnicode, const MineRenderConfig* config);
bool MineRenderInstall(void);
MineRenderHealth MineRenderGetHealth(void);

#endif
