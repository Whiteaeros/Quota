// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_STATION_RENDER_H
#define TESMIO_STATION_RENDER_H

struct TsmHost;

struct StationRenderHealth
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

void StationRenderInit(const TsmHost* host, unsigned char* exeBase,
                       void* printLeftUnicode, int hookEnabled,
                       int renderEnabled, int interactionEnabled);
bool StationRenderInstall(void);
StationRenderHealth StationRenderGetHealth(void);

#endif
