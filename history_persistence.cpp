// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#include "history_persistence.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <ctype.h>
#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace
{
enum LineageRead { LINEAGE_MISSING, LINEAGE_VALID, LINEAGE_INVALID };

static unsigned long long HashBytes(unsigned long long hash, const void* bytes, size_t count)
{
    const unsigned char* p = (const unsigned char*)bytes;
    for (size_t i = 0; i < count; ++i)
    {
        hash ^= p[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

static unsigned long long NameKey(const char* name)
{
    return HashBytes(1469598103934665603ULL, name, strlen(name));
}

static bool CopyFixed(const char* source, char* destination, size_t capacity)
{
    if (!source || !destination || capacity == 0) return false;
    size_t length = strnlen_s(source, capacity);
    if (length == 0 || length >= capacity) return false;
    memcpy(destination, source, length + 1);
    return true;
}

static bool FiniteNonnegative(double value)
{
    return _finite(value) != 0 && value >= 0.0;
}

static bool EnsureDirectory(const char* path)
{
    if (CreateDirectoryA(path, NULL)) return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}

static bool ValidLane(const HistoryPersistenceLane* lane)
{
    return lane && lane->baseDir && lane->directory && lane->kind && lane->idPrefix &&
        strlen(lane->idPrefix) == 1 && lane->lineagePrefix && lane->lineageMagic &&
        lane->ownerMagic && lane->identityMagic && strlen(lane->identityMagic) == 7;
}

static bool RawDirectory(const HistoryPersistenceLane* lane, const char* folder,
                         char* out, size_t capacity)
{
    return ValidLane(lane) && HistoryPersistenceSafeComponent(
        folder, HISTORY_PERSISTENCE_FOLDER_CAPACITY) &&
        _snprintf_s(out, capacity, _TRUNCATE, "%s\\stats\\%s\\%s",
                    lane->baseDir, folder, lane->directory) >= 0;
}

static LineageRead ReadLineage(const HistoryPersistenceLane* lane, const char* folder,
                               char* lineage, size_t capacity)
{
    char directory[512], path[640];
    if (!RawDirectory(lane, folder, directory, sizeof(directory)) ||
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\lineage.v1", directory) < 0)
        return LINEAGE_INVALID;
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
    {
        DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
            ? LINEAGE_MISSING : LINEAGE_INVALID;
    }
    char content[HISTORY_PERSISTENCE_FOLDER_CAPACITY + 16] = {};
    DWORD read = 0;
    bool ok = ReadFile(file, content, sizeof(content) - 1, &read, NULL) != 0;
    CloseHandle(file);
    size_t prefixLength = strlen(lane->lineageMagic);
    if (!ok || read <= prefixLength || memcmp(content, lane->lineageMagic, prefixLength) != 0)
        return LINEAGE_INVALID;
    size_t length = read - prefixLength;
    while (length && (content[prefixLength + length - 1] == '\r' ||
                      content[prefixLength + length - 1] == '\n')) --length;
    if (!length || length >= capacity) return LINEAGE_INVALID;
    memcpy(lineage, content + prefixLength, length);
    lineage[length] = 0;
    return HistoryPersistenceSafeComponent(lineage, capacity) ? LINEAGE_VALID : LINEAGE_INVALID;
}

static bool Directory(const HistoryPersistenceLane* lane, const char* folder,
                      char* out, size_t capacity)
{
    char resolved[HISTORY_PERSISTENCE_FOLDER_CAPACITY] = {};
    return HistoryPersistenceResolveFolder(lane, folder, resolved, sizeof(resolved)) &&
           RawDirectory(lane, resolved, out, capacity);
}

static bool IsLineageFolder(const HistoryPersistenceLane* lane, const char* folder)
{
    size_t prefixLength = strlen(lane->lineagePrefix);
    if (!folder || strncmp(folder, lane->lineagePrefix, prefixLength) != 0) return false;
    char directory[512], marker[640];
    if (!RawDirectory(lane, folder, directory, sizeof(directory)) ||
        _snprintf_s(marker, sizeof(marker), _TRUNCATE, "%s\\owner.v1", directory) < 0)
        return false;
    HANDLE file = CreateFileA(marker, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    char content[64] = {};
    DWORD read = 0;
    size_t expected = strlen(lane->ownerMagic);
    bool ok = expected <= sizeof(content) &&
              ReadFile(file, content, sizeof(content), &read, NULL) != 0 &&
              read == expected && memcmp(content, lane->ownerMagic, expected) == 0;
    CloseHandle(file);
    return ok;
}

static bool WriteLineageOwner(const HistoryPersistenceLane* lane, const char* lineage)
{
    char directory[512], marker[640];
    if (!RawDirectory(lane, lineage, directory, sizeof(directory)) ||
        _snprintf_s(marker, sizeof(marker), _TRUNCATE, "%s\\owner.v1", directory) < 0)
        return false;
    HANDLE file = CreateFileA(marker, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    DWORD length = (DWORD)strlen(lane->ownerMagic);
    bool ok = WriteFile(file, lane->ownerMagic, length, &written, NULL) != 0 &&
              written == length && FlushFileBuffers(file) != 0;
    CloseHandle(file);
    return ok;
}

static bool WriteLineage(const HistoryPersistenceLane* lane, const char* destination,
                         const char* lineage)
{
    if (!HistoryPersistenceSafeComponent(destination, HISTORY_PERSISTENCE_FOLDER_CAPACITY) ||
        !HistoryPersistenceSafeComponent(lineage, HISTORY_PERSISTENCE_FOLDER_CAPACITY) ||
        !IsLineageFolder(lane, lineage)) return false;
    char stats[512], folder[512], directory[512], path[640], temporary[640];
    if (_snprintf_s(stats, sizeof(stats), _TRUNCATE, "%s\\stats", lane->baseDir) < 0 ||
        _snprintf_s(folder, sizeof(folder), _TRUNCATE, "%s\\%s", stats, destination) < 0 ||
        _snprintf_s(directory, sizeof(directory), _TRUNCATE, "%s\\%s", folder, lane->directory) < 0 ||
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\lineage.v1", directory) < 0 ||
        _snprintf_s(temporary, sizeof(temporary), _TRUNCATE, "%s.tmp", path) < 0 ||
        !EnsureDirectory(stats) || !EnsureDirectory(folder) || !EnsureDirectory(directory)) return false;
    char content[HISTORY_PERSISTENCE_FOLDER_CAPACITY + 16] = {};
    int length = _snprintf_s(content, sizeof(content), _TRUNCATE, "%s%s\n",
                             lane->lineageMagic, lineage);
    if (length <= 0) return false;
    HANDLE file = CreateFileA(temporary, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = WriteFile(file, content, (DWORD)length, &written, NULL) != 0 &&
              written == (DWORD)length && FlushFileBuffers(file) != 0;
    CloseHandle(file);
    if (ok) ok = MoveFileExA(temporary, path,
                              MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    if (!ok) DeleteFileA(temporary);
    return ok;
}

static bool CopyArchive(const HistoryPersistenceLane* lane, const char* source,
                        const char* destination)
{
    char sourceDirectory[512], destinationDirectory[512], pattern[640];
    if (!RawDirectory(lane, source, sourceDirectory, sizeof(sourceDirectory)) ||
        !RawDirectory(lane, destination, destinationDirectory, sizeof(destinationDirectory)) ||
        _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s\\*.jsonl", sourceDirectory) < 0 ||
        !EnsureDirectory(destinationDirectory)) return false;
    WIN32_FIND_DATAA found = {};
    HANDLE search = FindFirstFileA(pattern, &found);
    if (search != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            char sourcePath[640], destinationPath[640];
            if (_snprintf_s(sourcePath, sizeof(sourcePath), _TRUNCATE, "%s\\%s",
                            sourceDirectory, found.cFileName) < 0 ||
                _snprintf_s(destinationPath, sizeof(destinationPath), _TRUNCATE, "%s\\%s",
                            destinationDirectory, found.cFileName) < 0 ||
                !CopyFileA(sourcePath, destinationPath, TRUE))
            { FindClose(search); return false; }
        } while (FindNextFileA(search, &found));
        FindClose(search);
    }
    else
    {
        DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return false;
    }
    char sourceIdentity[640], destinationIdentity[640];
    if (_snprintf_s(sourceIdentity, sizeof(sourceIdentity), _TRUNCATE,
                    "%s\\identities.v1", sourceDirectory) < 0 ||
        _snprintf_s(destinationIdentity, sizeof(destinationIdentity), _TRUNCATE,
                    "%s\\identities.v1", destinationDirectory) < 0) return false;
    if (!CopyFileA(sourceIdentity, destinationIdentity, TRUE))
    {
        DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return false;
    }
    return true;
}

static bool PromoteLineage(const HistoryPersistenceLane* lane, const char* source,
                           char* lineage, size_t capacity, bool linkSource)
{
    char stats[512];
    if (_snprintf_s(stats, sizeof(stats), _TRUNCATE, "%s\\stats", lane->baseDir) < 0 ||
        !EnsureDirectory(stats)) return false;
    FILETIME timestamp = {};
    GetSystemTimeAsFileTime(&timestamp);
    unsigned seed = timestamp.dwLowDateTime ^ timestamp.dwHighDateTime ^
                    GetCurrentProcessId() ^ GetTickCount();
    char folderPath[512];
    bool created = false;
    for (unsigned attempt = 0; attempt < 32; ++attempt)
    {
        unsigned value = seed + attempt * 0x9E3779B9u;
        if (_snprintf_s(lineage, capacity, _TRUNCATE, "%s%08X", lane->lineagePrefix, value) < 0 ||
            _snprintf_s(folderPath, sizeof(folderPath), _TRUNCATE, "%s\\%s", stats, lineage) < 0)
            return false;
        if (CreateDirectoryA(folderPath, NULL)) { created = true; break; }
        if (GetLastError() != ERROR_ALREADY_EXISTS) return false;
    }
    if (!created) return false;
    char directory[512];
    if (!RawDirectory(lane, lineage, directory, sizeof(directory))) return false;
    if (EnsureDirectory(directory) && WriteLineageOwner(lane, lineage) &&
        CopyArchive(lane, source, lineage) &&
        (!linkSource || WriteLineage(lane, source, lineage))) return true;
    // Nothing points at the copy yet. Left behind, every retry would add another.
    HistoryPersistenceRemoveDirectory(directory);
    RemoveDirectoryA(folderPath);
    return false;
}

static int Append(char* line, size_t capacity, size_t* used, const char* format, ...)
{
    if (*used >= capacity) return 0;
    va_list args;
    va_start(args, format);
    int written = _vsnprintf_s(line + *used, capacity - *used, _TRUNCATE, format, args);
    va_end(args);
    if (written < 0) return 0;
    *used += (size_t)written;
    return 1;
}

struct JsonCursor { const char* at; const char* end; };

static bool JsonLiteral(JsonCursor* cursor, const char* literal)
{
    size_t length = strlen(literal);
    if ((size_t)(cursor->end - cursor->at) < length || memcmp(cursor->at, literal, length) != 0)
        return false;
    cursor->at += length;
    return true;
}

static bool JsonBoolean(JsonCursor* cursor, int* value)
{
    if (JsonLiteral(cursor, "true")) { *value = 1; return true; }
    if (JsonLiteral(cursor, "false")) { *value = 0; return true; }
    return false;
}

static bool JsonString(JsonCursor* cursor, char* out, size_t capacity)
{
    if (!JsonLiteral(cursor, "\"") || capacity < 2) return false;
    size_t used = 0;
    while (cursor->at < cursor->end && *cursor->at != '"')
    {
        unsigned char c = (unsigned char)*cursor->at++;
        if (c < 32 || c == '\\' || used + 1 >= capacity) return false;
        out[used++] = (char)c;
    }
    if (cursor->at >= cursor->end || *cursor->at++ != '"' || used == 0) return false;
    out[used] = 0;
    return true;
}

static bool JsonInt(JsonCursor* cursor, int* out)
{
    if (cursor->at >= cursor->end) return false;
    const char* scan = cursor->at;
    if (*scan == '-') ++scan;
    if (scan >= cursor->end || *scan < '0' || *scan > '9') return false;
    if (*scan == '0' && scan + 1 < cursor->end && scan[1] >= '0' && scan[1] <= '9') return false;
    while (scan < cursor->end && *scan >= '0' && *scan <= '9') ++scan;
    char* parsedEnd = NULL;
    errno = 0;
    long value = strtol(cursor->at, &parsedEnd, 10);
    if (parsedEnd != scan || errno == ERANGE || value < INT_MIN || value > INT_MAX) return false;
    cursor->at = parsedEnd;
    *out = (int)value;
    return true;
}

static bool JsonDouble(JsonCursor* cursor, double* out)
{
    if (cursor->at >= cursor->end) return false;
    const char* scan = cursor->at;
    if (*scan == '-') ++scan;
    if (scan >= cursor->end || *scan < '0' || *scan > '9') return false;
    if (*scan == '0')
    {
        ++scan;
        if (scan < cursor->end && *scan >= '0' && *scan <= '9') return false;
    }
    else while (scan < cursor->end && *scan >= '0' && *scan <= '9') ++scan;
    if (scan < cursor->end && *scan == '.')
    {
        ++scan;
        if (scan >= cursor->end || *scan < '0' || *scan > '9') return false;
        while (scan < cursor->end && *scan >= '0' && *scan <= '9') ++scan;
    }
    if (scan < cursor->end && (*scan == 'e' || *scan == 'E'))
    {
        ++scan;
        if (scan < cursor->end && (*scan == '+' || *scan == '-')) ++scan;
        if (scan >= cursor->end || *scan < '0' || *scan > '9') return false;
        while (scan < cursor->end && *scan >= '0' && *scan <= '9') ++scan;
    }
    char* parsedEnd = NULL;
    errno = 0;
    double value = strtod(cursor->at, &parsedEnd);
    if (parsedEnd != scan || errno == ERANGE || !FiniteNonnegative(value)) return false;
    cursor->at = parsedEnd;
    *out = value;
    return true;
}

static bool ParseValueMap(const HistoryPersistenceLane* lane, JsonCursor* cursor,
                          HistoryPersistenceRow* row, int map)
{
    if (!JsonLiteral(cursor, "{")) return false;
    int count = 0;
    if (cursor->at < cursor->end && *cursor->at == '}')
    {
        ++cursor->at;
        return map == 0 || row->resourceCount == 0;
    }
    for (;;)
    {
        char name[HISTORY_PERSISTENCE_METRIC_NAME_CAPACITY];
        if (count >= HISTORY_PERSISTENCE_MAX_METRICS || !JsonString(cursor, name, sizeof(name)) ||
            !JsonLiteral(cursor, ":")) return false;
        if (map == 0)
        {
            unsigned long long key = NameKey(name);
            for (int i = 0; i < count; ++i)
                if (strcmp(row->resources[i].name, name) == 0 || row->resources[i].key == key)
                    return false;
            if (!JsonDouble(cursor, &row->resources[count].quantity)) return false;
            CopyFixed(name, row->resources[count].name, sizeof(row->resources[count].name));
            row->resources[count].key = key;
        }
        else
        {
            if (count >= row->resourceCount || strcmp(row->resources[count].name, name) != 0)
                return false;
            if (map == 1)
            {
                if (!JsonDouble(cursor, &row->resources[count].capacity)) return false;
            }
            else
            {
                int unit = 0;
                if (!JsonInt(cursor, &unit) || unit < lane->minimumUnitKind ||
                    unit > lane->maximumUnitKind) return false;
                row->resources[count].unitKind = unit;
            }
        }
        ++count;
        if (cursor->at >= cursor->end) return false;
        if (*cursor->at == '}') { ++cursor->at; break; }
        if (*cursor->at++ != ',') return false;
    }
    if (map == 0) row->resourceCount = count;
    return count == row->resourceCount;
}
} // namespace

bool HistoryPersistenceSafeComponent(const char* text, size_t capacity)
{
    if (!text || !text[0] || strnlen_s(text, capacity) >= capacity) return false;
    for (size_t i = 0; text[i]; ++i)
    {
        unsigned char c = (unsigned char)text[i];
        if (c < 32 || c == '"' || c == '\\' || c == '/' || c == ':' || c == '*' ||
            c == '?' || c == '<' || c == '>' || c == '|') return false;
    }
    return strcmp(text, ".") != 0 && strcmp(text, "..") != 0;
}

struct RememberedSlot
{
    char kind[16];
    char folder[HISTORY_PERSISTENCE_FOLDER_CAPACITY];
    char target[HISTORY_PERSISTENCE_FOLDER_CAPACITY];
    long long through;
};
// The oldest is forgotten first. One pump can add 32 for each of eight lanes, and it writes
// out everything queued by then.
#define REMEMBERED_SLOTS 512
static RememberedSlot g_slots[REMEMBERED_SLOTS];
static unsigned g_slotCount;

static RememberedSlot* FindSlot(const char* kind, const char* folder, long long loadState)
{
    RememberedSlot* found = NULL;
    unsigned first = g_slotCount > REMEMBERED_SLOTS ? g_slotCount - REMEMBERED_SLOTS : 0;
    for (unsigned i = first; loadState > 0 && i < g_slotCount; ++i)
    {
        RememberedSlot* slot = &g_slots[i % REMEMBERED_SLOTS];
        // The first overwrite after that context is the one that ended its use of the name.
        if (loadState <= slot->through && (!found || slot->through < found->through) &&
            strcmp(slot->kind, kind) == 0 && _stricmp(slot->folder, folder) == 0) found = slot;
    }
    return found;
}

void HistoryPersistenceRememberSlot(const char* kind, const char* folder, long long through,
                                    const char* target)
{
    if (through <= 0 || FindSlot(kind, folder, through)) return;
    RememberedSlot* slot = &g_slots[g_slotCount++ % REMEMBERED_SLOTS];
    strncpy_s(slot->kind, sizeof(slot->kind), kind, _TRUNCATE);
    strncpy_s(slot->folder, sizeof(slot->folder), folder, _TRUNCATE);
    strncpy_s(slot->target, sizeof(slot->target), target, _TRUNCATE);
    slot->through = through;
}

bool HistoryPersistenceSlotAsOf(const char* kind, const char* folder, long long loadState,
                                char* target, size_t capacity)
{
    const RememberedSlot* slot = FindSlot(kind, folder, loadState);
    if (slot) strncpy_s(target, capacity, slot->target, _TRUNCATE);
    return slot != NULL;
}

void HistoryPersistenceMoveSlot(const char* kind, const char* from, const char* to)
{
    for (int i = 0; i < REMEMBERED_SLOTS; ++i)
        if (strcmp(g_slots[i].kind, kind) == 0 && _stricmp(g_slots[i].target, from) == 0)
            strncpy_s(g_slots[i].target, sizeof(g_slots[i].target), to, _TRUNCATE);
}

bool HistoryPersistenceResolveFolder(const HistoryPersistenceLane* lane, const char* folder,
                                     char* resolved, size_t capacity)
{
    if (!ValidLane(lane) || !folder || !resolved ||
        !HistoryPersistenceSafeComponent(folder, HISTORY_PERSISTENCE_FOLDER_CAPACITY)) return false;
    if (HistoryPersistenceSlotAsOf(lane->kind, folder, lane->loadState, resolved, capacity))
        return resolved[0] != 0;
    char current[HISTORY_PERSISTENCE_FOLDER_CAPACITY] = {};
    CopyFixed(folder, current, sizeof(current));
    char visited[8][HISTORY_PERSISTENCE_FOLDER_CAPACITY] = {};
    for (int depth = 0; depth < 8; ++depth)
    {
        for (int prior = 0; prior < depth; ++prior)
            if (_stricmp(visited[prior], current) == 0) return false;
        CopyFixed(current, visited[depth], sizeof(visited[depth]));
        char next[HISTORY_PERSISTENCE_FOLDER_CAPACITY] = {};
        LineageRead result = ReadLineage(lane, current, next, sizeof(next));
        if (result == LINEAGE_MISSING)
        {
            strncpy_s(resolved, capacity, current, _TRUNCATE);
            return true;
        }
        if (result != LINEAGE_VALID) return false;
        CopyFixed(next, current, sizeof(current));
    }
    return false;
}

bool HistoryPersistenceAssociateSave(const HistoryPersistenceLane* lane, const char* sourceFolder,
                                     const char* destinationFolder, char* lineage, size_t capacity,
                                     long long sourceState)
{
    if (!ValidLane(lane)) return false;
    HistoryPersistenceLane then = *lane, now = *lane;
    then.loadState = sourceState;
    now.loadState = 0;
    if (!HistoryPersistenceSafeComponent(sourceFolder, HISTORY_PERSISTENCE_FOLDER_CAPACITY) ||
        !HistoryPersistenceSafeComponent(destinationFolder, HISTORY_PERSISTENCE_FOLDER_CAPACITY) ||
        !lineage || capacity < HISTORY_PERSISTENCE_FOLDER_CAPACITY ||
        !HistoryPersistenceResolveFolder(&then, sourceFolder, lineage, capacity)) return false;
    if (!IsLineageFolder(lane, lineage))
    {
        char promoted[HISTORY_PERSISTENCE_FOLDER_CAPACITY] = {};
        // A bare folder whose name has since gone to another republic keeps that link.
        bool reused = FindSlot(lane->kind, sourceFolder, sourceState) != NULL;
        if (!PromoteLineage(lane, lineage, promoted, sizeof(promoted), !reused)) return false;
        if (reused) HistoryPersistenceMoveSlot(lane->kind, lineage, promoted);
        CopyFixed(promoted, lineage, capacity);
    }
    char previous[HISTORY_PERSISTENCE_FOLDER_CAPACITY] = {};
    if (!HistoryPersistenceResolveFolder(&now, destinationFolder, previous, sizeof(previous)))
        previous[0] = 0;
    if (!WriteLineage(lane, destinationFolder, lineage)) return false;
    if (_stricmp(previous, lineage) != 0)
        HistoryPersistenceRememberSlot(lane->kind, destinationFolder, sourceState, previous);
    return true;
}

bool HistoryPersistenceFormatSchema1Row(const HistoryPersistenceLane* lane,
                                        const HistoryPersistenceRow* row, char* line,
                                        size_t capacity, size_t* length)
{
    if (!ValidLane(lane) || !row || !line || !length || row->resourceCount < 0 ||
        row->resourceCount > HISTORY_PERSISTENCE_MAX_METRICS) return false;
    size_t used = 0;
    char id[8];
    _snprintf_s(id, sizeof(id), _TRUNCATE, "%s%04d", lane->idPrefix, row->logicalId);
    if (!Append(line, capacity, &used,
        "{\"schema\":1,\"kind\":\"%s\",\"epoch\":\"%s\",\"y\":%d,\"d\":%d,"
        "\"id\":\"%s\",\"gen\":%d,\"def\":\"%s\",\"stock\":{",
        lane->kind, row->epoch, row->year, row->day, id, row->generation, row->definition)) return false;
    for (int i = 0; i < row->resourceCount; ++i)
        if (!Append(line, capacity, &used, "%s\"%s\":%.17g", i ? "," : "",
                    row->resources[i].name, row->resources[i].quantity)) return false;
    if (!Append(line, capacity, &used, "},\"capacity\":{")) return false;
    for (int i = 0; i < row->resourceCount; ++i)
        if (!Append(line, capacity, &used, "%s\"%s\":%.17g", i ? "," : "",
                    row->resources[i].name, row->resources[i].capacity)) return false;
    if (!Append(line, capacity, &used, "},\"unit\":{")) return false;
    for (int i = 0; i < row->resourceCount; ++i)
        if (!Append(line, capacity, &used, "%s\"%s\":%d", i ? "," : "",
                    row->resources[i].name, row->resources[i].unitKind)) return false;
    if (!Append(line, capacity, &used,
        "},\"samples\":%d,\"weight\":%.17g,\"complete_scan_weight\":%.17g,"
        "\"invalid_samples\":%d,\"complete\":%s,\"partial\":%s}\r\n",
        row->samples, row->weight, row->completeScanWeight, row->invalidSamples,
        row->complete ? "true" : "false", row->partial ? "true" : "false")) return false;
    *length = used;
    return true;
}

bool HistoryPersistenceParseSchema1Row(const HistoryPersistenceLane* lane, const char* line,
                                       size_t length, HistoryPersistenceRow* row)
{
    if (!ValidLane(lane) || !line || !length || length >= HISTORY_PERSISTENCE_LINE_CAPACITY || !row)
        return false;
    while (length && (line[length - 1] == '\r' || line[length - 1] == '\n')) --length;
    JsonCursor cursor = { line, line + length };
    memset(row, 0, sizeof(*row));
    char id[8], kindPrefix[128];
    int schema = 0;
    if (_snprintf_s(kindPrefix, sizeof(kindPrefix), _TRUNCATE,
                    ",\"kind\":\"%s\",\"epoch\":", lane->kind) < 0 ||
        !JsonLiteral(&cursor, "{\"schema\":") || !JsonInt(&cursor, &schema) || schema != 1 ||
        !JsonLiteral(&cursor, kindPrefix) ||
        !JsonString(&cursor, row->epoch, sizeof(row->epoch)) ||
        !HistoryPersistenceSafeComponent(row->epoch, sizeof(row->epoch)) ||
        !JsonLiteral(&cursor, ",\"y\":") || !JsonInt(&cursor, &row->year) ||
        !JsonLiteral(&cursor, ",\"d\":") || !JsonInt(&cursor, &row->day) ||
        row->year < 0 || row->day < 0 || row->day >= 365 ||
        !JsonLiteral(&cursor, ",\"id\":") || !JsonString(&cursor, id, sizeof(id)) ||
        strlen(id) != 5 || id[0] != lane->idPrefix[0] || id[1] < '0' || id[1] > '9' ||
        id[2] < '0' || id[2] > '9' || id[3] < '0' || id[3] > '9' ||
        id[4] < '0' || id[4] > '9') return false;
    row->logicalId = atoi(id + 1);
    if (row->logicalId <= 0 || !JsonLiteral(&cursor, ",\"gen\":") ||
        !JsonInt(&cursor, &row->generation) || row->generation <= 0 ||
        row->generation >= HISTORY_PERSISTENCE_MAX_GENERATION ||
        !JsonLiteral(&cursor, ",\"def\":") ||
        !JsonString(&cursor, row->definition, sizeof(row->definition)) ||
        !JsonLiteral(&cursor, ",\"stock\":") || !ParseValueMap(lane, &cursor, row, 0) ||
        !JsonLiteral(&cursor, ",\"capacity\":") || !ParseValueMap(lane, &cursor, row, 1) ||
        !JsonLiteral(&cursor, ",\"unit\":") || !ParseValueMap(lane, &cursor, row, 2) ||
        !JsonLiteral(&cursor, ",\"samples\":") || !JsonInt(&cursor, &row->samples) || row->samples <= 0 ||
        !JsonLiteral(&cursor, ",\"weight\":") || !JsonDouble(&cursor, &row->weight) || row->weight <= 0.0 ||
        !JsonLiteral(&cursor, ",\"complete_scan_weight\":") ||
        !JsonDouble(&cursor, &row->completeScanWeight) || row->completeScanWeight != row->weight ||
        !JsonLiteral(&cursor, ",\"invalid_samples\":") ||
        !JsonInt(&cursor, &row->invalidSamples) || row->invalidSamples != 0 ||
        !JsonLiteral(&cursor, ",\"complete\":") || !JsonBoolean(&cursor, &row->complete) ||
        !JsonLiteral(&cursor, ",\"partial\":") || !JsonBoolean(&cursor, &row->partial) ||
        !JsonLiteral(&cursor, "}") || cursor.at != cursor.end || (!row->complete && !row->partial))
        return false;
    row->complete = 1;
    return !lane->validateRow || lane->validateRow(row);
}

unsigned long long HistoryPersistenceSidecarChecksum(
    const HistoryPersistenceSidecarHeader* header, const HistoryPersistenceIdentity* identities)
{
    unsigned long long hash = 1469598103934665603ULL;
    hash = HashBytes(hash, &header->version, sizeof(header->version));
    hash = HashBytes(hash, &header->count, sizeof(header->count));
    hash = HashBytes(hash, &header->nextLogicalId, sizeof(header->nextLogicalId));
    return HashBytes(hash, identities, header->count * sizeof(*identities));
}

static bool ReadSidecar(const HistoryPersistenceLane* lane, const char* folder,
                        HistoryPersistenceIdentity* identities, int identityCapacity,
                        int* identityCount, int* nextLogicalId,
                        HistoryPersistenceSidecarState* state)
{
    *state = HISTORY_SIDECAR_UNREADABLE;
    if (!ValidLane(lane) || !identities || identityCapacity <= 0 || !identityCount || !nextLogicalId)
        return false;
    *identityCount = 0;
    *nextLogicalId = 1;
    char directory[512], path[640];
    if (!Directory(lane, folder, directory, sizeof(directory)) ||
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\identities.v1", directory) < 0) return false;
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
    {
        DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return false;
        *state = HISTORY_SIDECAR_MISSING;
        return true;
    }
    HistoryPersistenceSidecarHeader header = {};
    DWORD read = 0;
    LARGE_INTEGER size = {};
    if (!GetFileSizeEx(file, &size) || !ReadFile(file, &header, sizeof(header), &read, NULL))
    { CloseHandle(file); return false; }
    bool ok = read == sizeof(header) &&
        memcmp(header.magic, lane->identityMagic, 8) == 0 && header.version == 1 &&
        header.count <= (unsigned)identityCapacity && header.nextLogicalId > 0 &&
        header.nextLogicalId <= HISTORY_PERSISTENCE_MAX_LOGICAL_ID + 1;
    if (ok && header.count)
    {
        if (!ReadFile(file, identities, header.count * sizeof(*identities), &read, NULL))
        { CloseHandle(file); return false; }
        ok = read == header.count * sizeof(*identities);
    }
    // From here on every failure is a verdict about the content.
    *state = HISTORY_SIDECAR_CORRUPT;
    if (ok) ok = size.QuadPart == (LONGLONG)(sizeof(header) + header.count * sizeof(*identities)) &&
        header.checksum == HistoryPersistenceSidecarChecksum(&header, identities);
    CloseHandle(file);
    if (!ok) return false;
    int maximumLogicalId = 0;
    for (unsigned i = 0; i < header.count; ++i)
    {
        const HistoryPersistenceIdentity* a = &identities[i];
        if (a->logicalId <= 0 || a->logicalId > HISTORY_PERSISTENCE_MAX_LOGICAL_ID || a->generation <= 0 ||
            a->generation / 2 >= HISTORY_PERSISTENCE_MAX_GENERATION || !a->signature ||
            strnlen_s(a->definition, sizeof(a->definition)) == 0 ||
            strnlen_s(a->definition, sizeof(a->definition)) >= sizeof(a->definition) ||
            (lane->validateIdentity && !lane->validateIdentity(a, lane->validateIdentityContext)))
            return false;
        if (a->logicalId > maximumLogicalId) maximumLogicalId = a->logicalId;
        for (unsigned j = 0; j < i; ++j)
            if (a->logicalId == identities[j].logicalId ||
                (a->serializationIndex == identities[j].serializationIndex &&
                 a->quantizedX == identities[j].quantizedX &&
                 a->quantizedZ == identities[j].quantizedZ &&
                 a->signature == identities[j].signature)) return false;
    }
    if (header.nextLogicalId <= maximumLogicalId) return false;
    *identityCount = (int)header.count;
    *nextLogicalId = header.nextLogicalId;
    *state = HISTORY_SIDECAR_VALID;
    return true;
}

bool HistoryPersistenceLoadSidecar(const HistoryPersistenceLane* lane, const char* folder,
                                   HistoryPersistenceIdentity* identities, int identityCapacity,
                                   int* identityCount, int* nextLogicalId,
                                   HistoryPersistenceSidecarState* state)
{
    HistoryPersistenceSidecarState outcome = HISTORY_SIDECAR_UNREADABLE;
    bool ok = ReadSidecar(lane, folder, identities, identityCapacity,
                          identityCount, nextLogicalId, &outcome);
    // The table is read in place, so a rejected file has already written to it.
    if (!ok && identities && identityCapacity > 0)
        memset(identities, 0, sizeof(*identities) * (size_t)identityCapacity);
    if (state) *state = outcome;
    return ok;
}

bool HistoryPersistenceQuarantineSidecar(const HistoryPersistenceLane* lane, const char* folder)
{
    char directory[512], path[640], aside[640];
    if (!Directory(lane, folder, directory, sizeof(directory)) ||
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\identities.v1", directory) < 0)
        return false;
    unsigned seed = GetTickCount();
    for (unsigned attempt = 0; attempt < 32; ++attempt)
    {
        if (_snprintf_s(aside, sizeof(aside), _TRUNCATE, "%s.corrupt-%08X", path,
                        seed + attempt) < 0) return false;
        if (MoveFileExA(path, aside, MOVEFILE_WRITE_THROUGH)) return true;
        if (GetLastError() != ERROR_ALREADY_EXISTS) return false;
    }
    return false;
}

// Matches the raw text rather than parsing rows: a row the parser rejects today
// still occupies its id, because a later reader may accept it.
bool HistoryPersistenceScanMaximumId(const char* directory, char idPrefix, int limit,
                                     int* maximum)
{
    if (!directory || !maximum) return false;
    *maximum = 0;
    char pattern[640];
    if (_snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s\\*.jsonl", directory) < 0)
        return false;
    WIN32_FIND_DATAA found = {};
    HANDLE search = FindFirstFileA(pattern, &found);
    if (search == INVALID_HANDLE_VALUE)
    {
        DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
    }
    const char token[] = { '"', 'i', 'd', '"', ':', '"', idPrefix };
    const int tokenLength = (int)sizeof(token);
    static char block[65536];
    bool complete = true;
    do
    {
        if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char path[640];
        HANDLE file = INVALID_HANDLE_VALUE;
        if (_snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s", directory, found.cFileName) >= 0)
            file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                               OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (file == INVALID_HANDLE_VALUE) { complete = false; continue; }
        int matched = 0;       // characters of the token, then tokenLength while in digits
        long long value = 0;
        for (;;)
        {
            DWORD read = 0;
            if (!ReadFile(file, block, sizeof(block), &read, NULL)) { complete = false; break; }
            if (!read) break;
            for (DWORD i = 0; i < read; ++i)
            {
                char c = block[i];
                if (matched == tokenLength)
                {
                    if (c >= '0' && c <= '9')
                    {
                        if (value <= limit) value = value * 10 + (c - '0');
                        continue;
                    }
                    if (value > *maximum && value <= limit) *maximum = (int)value;
                    matched = 0;
                    value = 0;
                }
                // The token's only self-overlap is its leading quote.
                if (c == token[matched]) ++matched;
                else matched = c == '"' ? 1 : 0;
            }
        }
        if (value > *maximum && value <= limit) *maximum = (int)value;
        CloseHandle(file);
    } while (FindNextFileA(search, &found));
    if (GetLastError() != ERROR_NO_MORE_FILES) complete = false;
    FindClose(search);
    return complete;
}

bool HistoryPersistenceIsolateIdentities(const HistoryPersistenceLane* lane, const char* folder,
                                         HistoryPersistenceSidecarState state,
                                         int* nextLogicalId)
{
    char directory[512];
    int maximum = 0;
    if (state == HISTORY_SIDECAR_UNREADABLE ||
        !Directory(lane, folder, directory, sizeof(directory)) ||
        !HistoryPersistenceScanMaximumId(directory, lane->idPrefix[0],
                                         HISTORY_PERSISTENCE_MAX_LOGICAL_ID, &maximum))
        return false;
    *nextLogicalId = maximum + 1;
    return state != HISTORY_SIDECAR_CORRUPT || HistoryPersistenceQuarantineSidecar(lane, folder);
}

void HistoryPersistenceRemoveDirectory(const char* path)
{
    char pattern[640];
    if (_snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s\\*", path) < 0) return;
    WIN32_FIND_DATAA found = {};
    HANDLE search = FindFirstFileA(pattern, &found);
    if (search != INVALID_HANDLE_VALUE)
    {
        do
        {
            char file[640];
            if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                _snprintf_s(file, sizeof(file), _TRUNCATE, "%s\\%s", path, found.cFileName) >= 0)
                DeleteFileA(file);
        } while (FindNextFileA(search, &found));
        FindClose(search);
    }
    RemoveDirectoryA(path);
}

static HistoryPersistenceIdentity* FindPersistedIdentity(HistoryPersistenceIdentity* identities,
                                                         int count, int logicalId)
{
    for (int i = 0; i < count; ++i)
        if (identities[i].logicalId == logicalId) return &identities[i];
    return NULL;
}

bool HistoryPersistenceNoteArchivedRow(HistoryPersistenceIdentity* identities, int identityCount,
                                       int* nextLogicalId, const HistoryPersistenceRow* row)
{
    bool behind = false;
    if (row->logicalId >= *nextLogicalId)
    {
        *nextLogicalId = row->logicalId + 1;
        behind = true;
    }
    HistoryPersistenceIdentity* identity =
        FindPersistedIdentity(identities, identityCount, row->logicalId);
    if (identity && row->generation > identity->generation)
    {
        identity->generation = row->generation;
        behind = true;
    }
    return behind;
}

// Two entries with one anchor make the whole table invalid. The one just written is the
// building standing there now; the other was there before it.
static void DropOtherAnchors(HistoryPersistenceIdentity* identities, int* identityCount,
                             int logicalId)
{
    HistoryPersistenceIdentity kept = *FindPersistedIdentity(identities, *identityCount, logicalId);
    for (int i = 0; i < *identityCount;)
        if (identities[i].logicalId != logicalId &&
            identities[i].serializationIndex == kept.serializationIndex &&
            identities[i].quantizedX == kept.quantizedX &&
            identities[i].quantizedZ == kept.quantizedZ &&
            identities[i].signature == kept.signature)
            identities[i] = identities[--*identityCount];
        else ++i;
}

bool HistoryPersistenceMergeIdentity(HistoryPersistenceIdentity* identities, int* identityCount,
                                     int identityCapacity, int* nextLogicalId,
                                     const HistoryPersistenceIdentity* source,
                                     int replacedLogicalId)
{
    HistoryPersistenceIdentity* target =
        FindPersistedIdentity(identities, *identityCount, source->logicalId);
    if (target && source->generation < target->generation) return false;
    // The live collector reclaimed a slot: the retired id leaves the table with it.
    if (!target && replacedLogicalId > 0)
        target = FindPersistedIdentity(identities, *identityCount, replacedLogicalId);
    if (!target && *identityCount < identityCapacity) target = &identities[(*identityCount)++];
    if (!target) return false;
    *target = *source;
    DropOtherAnchors(identities, identityCount, source->logicalId);
    if (source->logicalId >= *nextLogicalId) *nextLogicalId = source->logicalId + 1;
    return true;
}

bool HistoryPersistenceMergeRowIdentity(HistoryPersistenceIdentity* identities,
                                        int* identityCount, int identityCapacity,
                                        int* nextLogicalId, const HistoryPersistenceRow* row)
{
    HistoryPersistenceIdentity* target =
        FindPersistedIdentity(identities, *identityCount, row->logicalId);
    if (target)
    {
        // Same generation: the event already recorded this anchor, or a newer one.
        if (row->generation <= target->generation) return false;
    }
    else
    {
        // An id below the watermark that is not in the table was retired. Only an
        // id nothing has announced yet - its event was lost - may enter from a row.
        if (row->logicalId < *nextLogicalId || *identityCount >= identityCapacity) return false;
        target = &identities[(*identityCount)++];
    }
    memset(target, 0, sizeof(*target));
    target->logicalId = row->logicalId;
    target->generation = row->generation;
    target->serializationIndex = row->serializationIndex;
    target->quantizedX = row->quantizedX;
    target->quantizedZ = row->quantizedZ;
    target->signature = row->signature;
    CopyFixed(row->definition, target->definition, sizeof(target->definition));
    DropOtherAnchors(identities, identityCount, row->logicalId);
    if (row->logicalId >= *nextLogicalId) *nextLogicalId = row->logicalId + 1;
    return true;
}

bool HistoryPersistenceSaveSidecar(const HistoryPersistenceLane* lane, const char* folderName,
                                   const HistoryPersistenceIdentity* identities, int identityCount,
                                   int nextLogicalId)
{
    if (!ValidLane(lane) || !identities || identityCount < 0 ||
        identityCount > HISTORY_PERSISTENCE_MAX_IDENTITIES) return false;
    char stats[512], folder[512], directory[512], path[640], temporary[640];
    if (_snprintf_s(stats, sizeof(stats), _TRUNCATE, "%s\\stats", lane->baseDir) < 0 ||
        _snprintf_s(folder, sizeof(folder), _TRUNCATE, "%s\\%s", stats, folderName) < 0 ||
        !EnsureDirectory(stats) || !EnsureDirectory(folder)) return false;
    if (!Directory(lane, folderName, directory, sizeof(directory)) || !EnsureDirectory(directory) ||
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\identities.v1", directory) < 0 ||
        _snprintf_s(temporary, sizeof(temporary), _TRUNCATE, "%s.tmp", path) < 0) return false;
    HistoryPersistenceSidecarHeader header = {};
    memcpy(header.magic, lane->identityMagic, 8);
    header.version = 1;
    header.count = (unsigned)identityCount;
    header.nextLogicalId = nextLogicalId;
    header.checksum = HistoryPersistenceSidecarChecksum(&header, identities);
    HANDLE file = CreateFileA(temporary, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = WriteFile(file, &header, sizeof(header), &written, NULL) != 0 && written == sizeof(header);
    DWORD bytes = (DWORD)(identityCount * sizeof(*identities));
    if (ok && bytes) ok = WriteFile(file, identities, bytes, &written, NULL) != 0 && written == bytes;
    if (ok) ok = FlushFileBuffers(file) != 0;
    CloseHandle(file);
    if (ok) ok = MoveFileExA(temporary, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    if (!ok) DeleteFileA(temporary);
    return ok;
}

// All lanes drain serially on the reporter. Reserve one full line at the end so
// even the largest valid row fits without reformatting or changing its limit.
static char s_batchText[2 * HISTORY_PERSISTENCE_LINE_CAPACITY];

bool HistoryPersistenceStageRow(const HistoryPersistenceLane* lane, HistoryPersistenceBatch* batch,
                                const HistoryPersistenceRow* row)
{
    if (batch->length > sizeof(s_batchText) - HISTORY_PERSISTENCE_LINE_CAPACITY ||
        !HistoryPersistenceSafeComponent(row->folder, sizeof(row->folder)) ||
        !HistoryPersistenceSafeComponent(row->epoch, sizeof(row->epoch))) return false;
    if (!batch->length)
    {
        batch->loadState = row->loadState;
        CopyFixed(row->folder, batch->folder, sizeof(batch->folder));
        CopyFixed(row->epoch, batch->epoch, sizeof(batch->epoch));
    }
    else if (row->loadState != batch->loadState || strcmp(row->folder, batch->folder) ||
             strcmp(row->epoch, batch->epoch)) return false;
    size_t length = 0;
    if (!HistoryPersistenceFormatSchema1Row(lane, row, s_batchText + batch->length,
                                            HISTORY_PERSISTENCE_LINE_CAPACITY, &length)) return false;
    batch->length += length;
    return true;
}

bool HistoryPersistenceFlushRows(const HistoryPersistenceLane* lane, HistoryPersistenceBatch* batch)
{
    if (!batch->length) return false;
    char stats[512], folder[512], directory[512], path[640];
    HistoryPersistenceLane then = *lane;
    then.loadState = batch->loadState;
    if (!HistoryPersistenceResolveFolder(&then, batch->folder, batch->canonical, sizeof(batch->canonical)) ||
        _snprintf_s(stats, sizeof(stats), _TRUNCATE, "%s\\stats", lane->baseDir) < 0 ||
        _snprintf_s(folder, sizeof(folder), _TRUNCATE, "%s\\%s", stats, batch->canonical) < 0 ||
        _snprintf_s(directory, sizeof(directory), _TRUNCATE, "%s\\%s", folder, lane->directory) < 0 ||
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s.jsonl", directory, batch->epoch) < 0)
        return false;
    if (!EnsureDirectory(stats) || !EnsureDirectory(folder) || !EnsureDirectory(directory)) return false;
    HANDLE file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER zero = {}, original = {};
    if (!SetFilePointerEx(file, zero, &original, FILE_END)) { CloseHandle(file); return false; }
    DWORD written = 0;
    bool ok = WriteFile(file, s_batchText, (DWORD)batch->length, &written, NULL) != 0 &&
              written == batch->length &&
              FlushFileBuffers(file) != 0;
    if (!ok && SetFilePointerEx(file, original, NULL, FILE_BEGIN))
    {
        SetEndOfFile(file);
        FlushFileBuffers(file);
    }
    CloseHandle(file);
    return ok;
}

void HistoryPersistenceCloseArchive(HistoryPersistenceArchiveReader* reader)
{
    if (!reader) return;
    HANDLE file = (HANDLE)reader->file;
    if (file && file != INVALID_HANDLE_VALUE) CloseHandle(file);
    reader->file = INVALID_HANDLE_VALUE;
}

bool HistoryPersistenceFormatEpoch(char* out, size_t capacity, long long sequence)
{
    SYSTEMTIME utc = {};
    GetSystemTime(&utc);
    return out && _snprintf_s(out, capacity, _TRUNCATE,
        "%04u%02u%02uT%02u%02u%02u%03uZ-%08lX-%08lX-%lld",
        utc.wYear, utc.wMonth, utc.wDay, utc.wHour, utc.wMinute, utc.wSecond,
        utc.wMilliseconds, GetCurrentProcessId(), GetTickCount(), sequence) > 0;
}

// The stamp is recognised by shape and by naming a real moment, so an epoch from before
// stamps - which starts with eight hex digits and a dash - can never be read as one.
static bool ReadSourceStamp(const char* name, char* stamp)
{
    static const char shape[] = "ddddddddTdddddddddZ-";
    for (size_t i = 0; shape[i]; ++i)
        if (shape[i] == 'd' ? (name[i] < '0' || name[i] > '9') : name[i] != shape[i]) return false;
    SYSTEMTIME utc = {};
    FILETIME ignored = {};
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (sscanf_s(name, "%4d%2d%2dT%2d%2d%2d", &year, &month, &day, &hour, &minute, &second) != 6)
        return false;
    utc.wYear = (WORD)year; utc.wMonth = (WORD)month; utc.wDay = (WORD)day;
    utc.wHour = (WORD)hour; utc.wMinute = (WORD)minute; utc.wSecond = (WORD)second;
    if (!SystemTimeToFileTime(&utc, &ignored)) return false;
    memcpy(stamp, name, HISTORY_PERSISTENCE_STAMP_CAPACITY - 1);
    stamp[HISTORY_PERSISTENCE_STAMP_CAPACITY - 1] = 0;
    return true;
}

static bool ReadSourceUptime(const char* name, unsigned long* uptime)
{
    static const char shape[] = "xxxxxxxx-xxxxxxxx-";
    for (size_t i = 0; shape[i]; ++i)
        if (shape[i] == 'x' ? !isxdigit((unsigned char)name[i]) : name[i] != '-') return false;
    *uptime = strtoul(name + 9, NULL, 16);
    return true;
}

static bool HistoryOrdinal(int year, int day, long long* ordinal);

static bool DateSchema1Row(void* context, char* line, size_t length, const char* fileEpoch,
                           long long* ordinal, bool* sameEpoch)
{
    static HistoryPersistenceRow row;
    if (!HistoryPersistenceParseSchema1Row((const HistoryPersistenceLane*)context, line, length,
                                           &row) ||
        !HistoryOrdinal(row.year, row.day, ordinal)) return false;
    *sameEpoch = strcmp(row.epoch, fileEpoch) == 0;
    return true;
}

// Dates the first valid row at or after `offset`, or with `last` the last one.
static bool DateSourceRow(HANDLE file, LONGLONG offset, bool last,
                          HistoryPersistenceDateRow dateRow, void* context, const char* epoch,
                          long long* ordinal, bool* sameEpoch)
{
    static char line[HISTORY_PERSISTENCE_LINE_CAPACITY + 1], block[16384];
    LARGE_INTEGER start = {};
    start.QuadPart = offset;
    if (!SetFilePointerEx(file, start, NULL, FILE_BEGIN)) return false;
    bool found = false, usable = offset == 0; // a line cut by the offset is not a line
    size_t length = 0;
    for (;;)
    {
        DWORD read = 0;
        if (!ReadFile(file, block, sizeof(block), &read, NULL)) return found;
        for (DWORD i = 0; i <= read; ++i)
        {
            bool end = i == read;
            if (end && read) break; // the line goes on in the next block
            if (!end)
            {
                if (length < HISTORY_PERSISTENCE_LINE_CAPACITY) line[length++] = block[i];
                else usable = false;
                if (block[i] != '\n') continue;
            }
            line[length] = 0;
            long long value = 0;
            bool same = false;
            if (usable && length && dateRow(context, line, length, epoch, &value, &same))
            {
                *ordinal = value;
                *sameEpoch = same;
                found = true;
                if (!last) return true;
            }
            usable = true;
            length = 0;
        }
        if (!read) return found;
    }
}

void HistoryPersistenceReadSourceKey(const char* path, unsigned long long fileTime,
                                     HistoryPersistenceDateRow dateRow, void* context,
                                     HistoryPersistenceSourceKey* key)
{
    memset(key, 0, sizeof(*key));
    key->firstOrdinal = key->lastOrdinal = -1;
    key->fileTime = fileTime;
    const char* name = strrchr(path, '\\');
    name = name ? name + 1 : path;
    char epoch[HISTORY_PERSISTENCE_EPOCH_CAPACITY] = {};
    size_t length = strlen(name);
    if (length > 6 && length - 6 < sizeof(epoch)) memcpy(epoch, name, length - 6);
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    // A session appends in date order, so its span is in its first and last rows. They
    // are the first and last rows the lane would accept: anything can follow or precede
    // them in a damaged file, and a date nobody would show must not rank a session.
    LARGE_INTEGER size = {};
    bool firstOwn = false, lastOwn = false;
    if (GetFileSizeEx(file, &size) &&
        DateSourceRow(file, 0, false, dateRow, context, epoch, &key->firstOrdinal, &firstOwn))
        for (LONGLONG window = HISTORY_PERSISTENCE_LINE_CAPACITY;; window *= 2)
        {
            LONGLONG offset = size.QuadPart > window ? size.QuadPart - window : 0;
            if (DateSourceRow(file, offset, true, dateRow, context, epoch,
                              &key->lastOrdinal, &lastOwn) || !offset) break;
        }
    CloseHandle(file);
    // The name dates the session only if the rows inside it say it is theirs.
    if (firstOwn && lastOwn && !ReadSourceStamp(name, key->stamp))
        key->hasUptime = ReadSourceUptime(name, &key->uptime) ? 1 : 0;
}

bool HistoryPersistenceSettleSourceOrder(HistoryPersistenceSourceKey* keys, const char* paths,
                                         size_t pathStride, int count)
{
    static int order[HISTORY_PERSISTENCE_FILE_CAPACITY];
    int sessions = 0;
    bool usable = true;
    for (int i = 0; i < count && i < HISTORY_PERSISTENCE_FILE_CAPACITY; ++i)
    {
        keys[i].fileTimeProven = 0;
        if (keys[i].stamp[0] || keys[i].lastOrdinal < 0) continue;
        // Nor does the game start in the first seconds after the machine does.
        usable = usable && keys[i].hasUptime && keys[i].uptime >= 10000 && keys[i].fileTime;
        int at = sessions++;
        while (at > 0 && (keys[order[at - 1]].fileTime > keys[i].fileTime ||
                          (keys[order[at - 1]].fileTime == keys[i].fileTime &&
                           strcmp(paths + (size_t)order[at - 1] * pathStride,
                                  paths + (size_t)i * pathStride) > 0)))
        {
            order[at] = order[at - 1];
            --at;
        }
        order[at] = i;
    }
    if (sessions < 2) return true;
    // All in milliseconds. A session began at boot + uptime, lasted at least as long as
    // its days take at a speed the game does not reach, and ended at its file time. Walk
    // them in file-time order keeping the range of boot times that explains every one; a
    // later boot may explain the rest, if the machine can have been restarted in between.
    const long long slack = 500, perDay = 250;
    long long earliest = LLONG_MIN, latest = LLONG_MAX, previousEnd = 0;
    for (int i = 0; usable && i < sessions; ++i)
    {
        const HistoryPersistenceSourceKey* key = &keys[order[i]];
        long long end = (long long)(key->fileTime / 10000);
        long long boot = end - key->uptime - (key->lastOrdinal - key->firstOrdinal) * perDay;
        long long after = i ? previousEnd - key->uptime : LLONG_MIN;
        long long from = after > earliest ? after : earliest;
        long long to = boot < latest ? boot : latest;
        if (i == 0 || from <= to + slack) { earliest = from; latest = to; }
        else if (boot >= previousEnd - slack) { earliest = LLONG_MIN; latest = boot; }
        else usable = false;
        previousEnd = end;
    }
    for (int i = 0; usable && i < sessions; ++i) keys[order[i]].fileTimeProven = 1;
    return usable;
}

// Stamped sessions sort by when they were played, and so do older ones whose file times
// are proven. Failing that they sort by the last in-game day they reached, then by the
// later start: whatever day a session then loses to a newer-ranked one, that one reaches
// at least as far. It is still a guess about which of two branches is the current one.
int HistoryPersistenceCompareSources(const HistoryPersistenceSourceKey* left, const char* leftPath,
                                     const HistoryPersistenceSourceKey* right,
                                     const char* rightPath)
{
    int stamp = strcmp(left->stamp, right->stamp);
    if (stamp) return stamp > 0 ? -1 : 1;
    if (left->fileTimeProven && right->fileTimeProven && left->fileTime != right->fileTime)
        return left->fileTime > right->fileTime ? -1 : 1;
    if (left->lastOrdinal != right->lastOrdinal)
        return left->lastOrdinal > right->lastOrdinal ? -1 : 1;
    if (left->firstOrdinal != right->firstOrdinal)
        return left->firstOrdinal > right->firstOrdinal ? -1 : 1;
    int path = strcmp(leftPath, rightPath);
    return path > 0 ? -1 : path < 0 ? 1 : 0;
}

bool HistoryPersistenceBeginArchive(const HistoryPersistenceLane* lane, const char* folder,
                                     HistoryPersistenceArchiveReader* reader)
{
    if (!reader) return false;
    HistoryPersistenceCloseArchive(reader);
    memset(reader, 0, sizeof(*reader));
    reader->file = INVALID_HANDLE_VALUE;
    reader->currentFileRank = -1;
    char directory[512], pattern[640];
    if (!Directory(lane, folder, directory, sizeof(directory)) ||
        _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s\\*.jsonl", directory) < 0) return true;
    WIN32_FIND_DATAA found = {};
    HANDLE search = FindFirstFileA(pattern, &found);
    if (search == INVALID_HANDLE_VALUE)
    {
        DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
    }
    do
    {
        if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char path[HISTORY_PERSISTENCE_PATH_CAPACITY];
        if (_snprintf_s(path, sizeof(path), _TRUNCATE,
                        "%s\\%s", directory, found.cFileName) < 0) continue;
        unsigned long long timestamp =
            ((unsigned long long)found.ftLastWriteTime.dwHighDateTime << 32) |
            found.ftLastWriteTime.dwLowDateTime;
        HistoryPersistenceSourceKey key;
        HistoryPersistenceReadSourceKey(path, timestamp, DateSchema1Row, (void*)lane, &key);
        int slot = reader->fileCount;
        if (slot >= HISTORY_PERSISTENCE_FILE_CAPACITY)
        {
            reader->truncated = 1;
            slot = 0;
            for (int i = 1; i < reader->fileCount; ++i)
                if (HistoryPersistenceCompareSources(&reader->keys[i], reader->files[i],
                                                     &reader->keys[slot],
                                                     reader->files[slot]) > 0) slot = i;
            if (HistoryPersistenceCompareSources(&key, path, &reader->keys[slot],
                                                 reader->files[slot]) >= 0) continue;
        }
        else ++reader->fileCount;
        CopyFixed(path, reader->files[slot], sizeof(reader->files[slot]));
        reader->keys[slot] = key;
    } while (FindNextFileA(search, &found));
    FindClose(search);
    reader->orderInferred = !HistoryPersistenceSettleSourceOrder(
        reader->keys, reader->files[0], sizeof(reader->files[0]), reader->fileCount);
    for (int i = 0; i < reader->fileCount; ++i)
        for (int j = i + 1; j < reader->fileCount; ++j)
            if (HistoryPersistenceCompareSources(&reader->keys[i], reader->files[i],
                                                 &reader->keys[j], reader->files[j]) > 0)
            {
                char swap[HISTORY_PERSISTENCE_PATH_CAPACITY];
                memcpy(swap, reader->files[i], sizeof(swap));
                memcpy(reader->files[i], reader->files[j], sizeof(swap));
                memcpy(reader->files[j], swap, sizeof(swap));
                HistoryPersistenceSourceKey swapKey = reader->keys[i];
                reader->keys[i] = reader->keys[j];
                reader->keys[j] = swapKey;
            }
    return true;
}

void HistoryPersistenceBeginReplay(HistoryPersistenceArchiveReader* reader,
                                   HistoryPersistenceProjection* projection)
{
    if (!reader || !projection) return;
    HistoryPersistenceCloseArchive(reader);
    reader->replaying = 1;
    reader->fileIndex = reader->fileCount - 1;
    projection->replaying = 1;
}

int HistoryPersistenceReadArchiveLine(HistoryPersistenceArchiveReader* reader)
{
    if (!reader) return -1;
    reader->lineLength = 0;
    for (;;)
    {
        HANDLE file = (HANDLE)reader->file;
        if (file == INVALID_HANDLE_VALUE)
        {
            // Survey: rank 0 upward, newest first. Replay: back down, oldest first.
            if (reader->fileIndex < 0 || reader->fileIndex >= reader->fileCount) return 0;
            reader->currentFileRank = reader->fileIndex;
            reader->fileIndex += reader->replaying ? -1 : 1;
            file = CreateFileA(reader->files[reader->currentFileRank], GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, NULL);
            reader->file = file;
            reader->inputAt = reader->inputCount = 0;
            if (file == INVALID_HANDLE_VALUE) return -1;
        }
        if (reader->inputAt == reader->inputCount)
        {
            if (!ReadFile(file, reader->input, sizeof(reader->input), &reader->inputCount, NULL)) return -1;
            reader->inputAt = 0;
            if (!reader->inputCount)
            {
                CloseHandle(file);
                reader->file = INVALID_HANDLE_VALUE;
                if (reader->lineLength) return 1;
                continue;
            }
        }
        char c = (char)reader->input[reader->inputAt++];
        // A blank or over-long line costs that line. It must not cost the rest of the
        // archive, least of all now that the oldest file is replayed first. An
        // over-long line comes back at full capacity, which no parser accepts.
        if (c == '\n')
        {
            if (reader->lineLength) return 1;
            continue;
        }
        if (reader->lineLength < HISTORY_PERSISTENCE_LINE_CAPACITY)
            reader->line[reader->lineLength++] = c;
    }
}

static bool HistoryOrdinal(int year, int day, long long* ordinal)
{
    if (!ordinal || year < 0 || day < 0 || day >= 365) return false;
    long long value = (long long)year * 365 + day;
    if (value < 0 || value > 0x7fffffffLL) return false;
    *ordinal = value;
    return true;
}

void HistoryPersistenceInitProjection(HistoryPersistenceProjection* projection,
                                      int liveYear, int liveDay)
{
    if (!projection) return;
    memset(projection, 0, sizeof(*projection));
    projection->archiveSourceRank = -1;
    projection->liveValid = HistoryOrdinal(liveYear, liveDay,
                                            &projection->cutoffOrdinal) ? 1 : 0;
    projection->cutoffValid = projection->liveValid;
}

bool HistoryPersistenceProjectRow(HistoryPersistenceProjection* projection, int sourceRank,
                                  int year, int day)
{
    long long ordinal = 0;
    if (!projection || !HistoryOrdinal(year, day, &ordinal)) return false;
    if (sourceRank < 0)
    {
        projection->liveValid = 1;
        if (!projection->liveRowValid || ordinal < projection->liveRowOrdinal)
        {
            projection->liveRowValid = 1;
            projection->liveRowOrdinal = ordinal;
        }
        if (!projection->cutoffValid || ordinal < projection->cutoffOrdinal)
        {
            projection->cutoffValid = 1;
            projection->cutoffOrdinal = ordinal;
        }
        return true;
    }
    if (sourceRank >= HISTORY_PERSISTENCE_FILE_CAPACITY) return false;
    // A rank the survey never saw a dated row from still holds its zero cutoff,
    // which admits nothing.
    if (projection->replaying)
        return ordinal < projection->sourceCutoff[sourceRank] &&
               (!projection->liveRowValid || ordinal < projection->liveRowOrdinal);
    if (!projection->archiveSourceValid || sourceRank != projection->archiveSourceRank)
    {
        if (projection->archiveSourceValid && sourceRank < projection->archiveSourceRank)
            return false;
        if (projection->archiveMinimumValid &&
            (!projection->cutoffValid ||
             projection->archiveMinimumOrdinal < projection->cutoffOrdinal))
        {
            projection->cutoffValid = 1;
            projection->cutoffOrdinal = projection->archiveMinimumOrdinal;
        }
        projection->archiveSourceValid = 1;
        projection->archiveSourceRank = sourceRank;
        projection->archiveMinimumValid = 0;
        projection->sourceCutoff[sourceRank] =
            projection->cutoffValid ? projection->cutoffOrdinal : LLONG_MAX;
    }
    if (projection->cutoffValid && ordinal >= projection->cutoffOrdinal) return false;
    if (!projection->archiveMinimumValid || ordinal < projection->archiveMinimumOrdinal)
    {
        projection->archiveMinimumValid = 1;
        projection->archiveMinimumOrdinal = ordinal;
    }
    return true;
}

// Three unstamped sessions: days 100-200, back to an older save for days 150-180, then,
// after a restart, days 180-190. Only the file times know the first is not the newest.
static bool FileTimeSelfTest(void)
{
    static const long long first[3] = { 100, 150, 180 }, last[3] = { 200, 180, 190 };
    static const unsigned long uptime[3] = { 3600000, 9000000, 600000 };
    static const unsigned long long end[3] = { 1000000000, 1003000000, 1010000000 };
    const char paths[3][2] = { "a", "b", "c" };
    HistoryPersistenceSourceKey keys[3] = {};
    for (int i = 0; i < 3; ++i)
    {
        keys[i].firstOrdinal = first[i]; keys[i].lastOrdinal = last[i];
        keys[i].uptime = uptime[i]; keys[i].hasUptime = 1;
        keys[i].fileTime = end[i] * 10000;
    }
    if (!HistoryPersistenceSettleSourceOrder(keys, paths[0], sizeof(paths[0]), 3) ||
        HistoryPersistenceCompareSources(&keys[1], "b", &keys[0], "a") >= 0 ||
        HistoryPersistenceCompareSources(&keys[2], "c", &keys[1], "b") >= 0) return false;
    // The same archive, unpacked: every file written within a second.
    for (int i = 0; i < 3; ++i) keys[i].fileTime = (2000000000ULL + i * 300) * 10000;
    return !HistoryPersistenceSettleSourceOrder(keys, paths[0], sizeof(paths[0]), 3) &&
           HistoryPersistenceCompareSources(&keys[0], "a", &keys[1], "b") < 0;
}

static bool SourceOrderSelfTest(void)
{
    HistoryPersistenceSourceKey early = {}, late = {};
    early.firstOrdinal = 100; early.lastOrdinal = 200; early.fileTime = 900;
    late.firstOrdinal = 200;  late.lastOrdinal = 300;  late.fileTime = 10;
    // The in-game span decides, whatever the copy did to the file times.
    if (HistoryPersistenceCompareSources(&late, "a", &early, "z") >= 0 ||
        HistoryPersistenceCompareSources(&early, "z", &late, "a") <= 0) return false;
    // A stamp outranks any file written before stamps existed, and stamps sort.
    char stampA[HISTORY_PERSISTENCE_STAMP_CAPACITY], stampB[HISTORY_PERSISTENCE_STAMP_CAPACITY];
    if (!ReadSourceStamp("20261222T060644123Z-0000012C-0001E240-1.jsonl", stampA) ||
        !ReadSourceStamp("20261222T060644124Z-0000012C-0001E241-2.jsonl", stampB) ||
        ReadSourceStamp("0000012C-0001E240-1.jsonl", stampB) ||
        ReadSourceStamp("20261322T060644124Z-0000012C-0001E241-2.jsonl", stampB)) return false;
    memcpy(early.stamp, stampA, sizeof(stampA));
    if (HistoryPersistenceCompareSources(&early, "a", &late, "z") >= 0) return false;
    memcpy(late.stamp, stampB, sizeof(stampB));
    if (HistoryPersistenceCompareSources(&late, "a", &early, "z") >= 0) return false;
    // A full tie falls through to the name. An unproven file time decides nothing.
    HistoryPersistenceSourceKey older = late, newer = late;
    newer.fileTime = older.fileTime + 1;
    if (HistoryPersistenceCompareSources(&newer, "a", &older, "z") <= 0 ||
        !FileTimeSelfTest()) return false;
    return HistoryPersistenceCompareSources(&older, "z.jsonl", &older, "a.jsonl") < 0 &&
           HistoryPersistenceCompareSources(&older, "a.jsonl", &older, "z.jsonl") > 0;
}

// The replay must admit exactly what the survey admitted, in ascending order.
static bool ReplaySelfTest(void)
{
    static HistoryPersistenceProjection projection;
    static HistoryPersistenceArchiveReader reader;
    static const int days[3][4] = { { 6, 7, 8, 9 }, { 3, 4, 5, 6 }, { 1, 2, 3, 8 } };
    static const bool admitted[3][4] = {
        { true, true, true, false }, { true, true, true, false }, { true, true, false, false }
    };
    memset(&reader, 0, sizeof(reader));
    reader.file = INVALID_HANDLE_VALUE;
    reader.fileCount = 3;
    HistoryPersistenceInitProjection(&projection, 1, 9);
    for (int rank = 0; rank < 3; ++rank)
        for (int i = 0; i < 4; ++i)
            if (HistoryPersistenceProjectRow(&projection, rank, 1, days[rank][i]) !=
                admitted[rank][i]) return false;
    HistoryPersistenceBeginReplay(&reader, &projection);
    if (reader.fileIndex != 2 || !reader.replaying) return false;
    int previous = 0;
    for (int rank = 2; rank >= 0; --rank)
        for (int i = 0; i < 4; ++i)
        {
            bool kept = HistoryPersistenceProjectRow(&projection, rank, 1, days[rank][i]);
            if (kept != admitted[rank][i] || (kept && days[rank][i] <= previous)) return false;
            if (kept) previous = days[rank][i];
        }
    return previous == 8 && !HistoryPersistenceProjectRow(&projection, 3, 1, 1);
}

bool HistoryPersistenceProjectionSelfTest(void)
{
    if (!SourceOrderSelfTest() || !ReplaySelfTest()) return false;
    static HistoryPersistenceProjection projection;
    HistoryPersistenceInitProjection(&projection, -1, -1);
    if (!HistoryPersistenceProjectRow(&projection, 0, 1, 3) ||
        !HistoryPersistenceProjectRow(&projection, 0, 1, 4) ||
        !HistoryPersistenceProjectRow(&projection, 1, 1, 1) ||
        !HistoryPersistenceProjectRow(&projection, 1, 1, 2) ||
        HistoryPersistenceProjectRow(&projection, 1, 1, 3)) return false;
    HistoryPersistenceInitProjection(&projection, -1, -1);
    if (!HistoryPersistenceProjectRow(&projection, 0, 1, 3) ||
        !HistoryPersistenceProjectRow(&projection, 0, 1, 4) ||
        !HistoryPersistenceProjectRow(&projection, 1, 1, 1) ||
        !HistoryPersistenceProjectRow(&projection, 1, 1, 2) ||
        HistoryPersistenceProjectRow(&projection, 1, 1, 5) ||
        HistoryPersistenceProjectRow(&projection, 1, 1, 6)) return false;
    HistoryPersistenceInitProjection(&projection, 1, 3);
    if (!HistoryPersistenceProjectRow(&projection, 0, 1, 1) ||
        !HistoryPersistenceProjectRow(&projection, 0, 1, 2) ||
        HistoryPersistenceProjectRow(&projection, 0, 1, 3)) return false;
    HistoryPersistenceInitProjection(&projection, -1, -1);
    if (!HistoryPersistenceProjectRow(&projection, 0, 1, 5) ||
        !HistoryPersistenceProjectRow(&projection, 0, 1, 6) ||
        !HistoryPersistenceProjectRow(&projection, -1, 1, 3) ||
        !HistoryPersistenceProjectRow(&projection, 0, 1, 2) ||
        HistoryPersistenceProjectRow(&projection, 0, 1, 4)) return false;
    return true;
}
