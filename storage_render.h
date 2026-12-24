// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_STORAGE_RENDER_H
#define TESMIO_STORAGE_RENDER_H

struct TsmHost;

struct StorageRenderHealth
{
    int configured;
    int installed;
    int renderEnabled;
    int interactionEnabled;
    int graphEnabled;
    unsigned long renderThreadId;
    unsigned long long hookCalls;
    unsigned long long panelsDrawn;
    unsigned long long renderFaults;
    unsigned long long interactionFaults;
    unsigned long long graphFaults;
};

void StorageRenderInit(const TsmHost* host, unsigned char* exeBase,
                       void* printLeftUnicode, int hookEnabled,
                       int renderEnabled, int interactionEnabled);
bool StorageRenderInstall(void);
StorageRenderHealth StorageRenderGetHealth(void);

#endif
