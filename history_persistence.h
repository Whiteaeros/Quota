// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_HISTORY_PERSISTENCE_H
#define TESMIO_HISTORY_PERSISTENCE_H

#include <stddef.h>

// The largest identity table any lane keeps. Each lane still passes its own
// capacity; this only bounds what SaveSidecar will agree to write.
#define HISTORY_PERSISTENCE_MAX_IDENTITIES 1024
#define HISTORY_PERSISTENCE_MAX_LOGICAL_ID 9999
// Rows must stay below this and tables below twice it. Both are far past anything a
// republic reaches, and leave a generation read from disk room to be incremented.
#define HISTORY_PERSISTENCE_MAX_GENERATION 1000000000
#define HISTORY_PERSISTENCE_MAX_METRICS 128
#define HISTORY_PERSISTENCE_FOLDER_CAPACITY 80
#define HISTORY_PERSISTENCE_EPOCH_CAPACITY 64
#define HISTORY_PERSISTENCE_DEFINITION_CAPACITY 256
#define HISTORY_PERSISTENCE_METRIC_NAME_CAPACITY 64
#define HISTORY_PERSISTENCE_LINE_CAPACITY 65536
// Epoch files accumulate across sessions. This bound must comfortably exceed
// the render window; rejecting the whole archive when it fills hides all prior
// history even though every JSONL row remains valid on disk.
#define HISTORY_PERSISTENCE_FILE_CAPACITY 1024
#define HISTORY_PERSISTENCE_PATH_CAPACITY 260
// Archive lines a lane may parse per 50 ms reporter pump while it seeds. The
// seed reads the archive twice (see HistoryPersistenceBeginReplay), and live
// collection waits for it, so this is deliberately larger than the live budget.
#define HISTORY_PERSISTENCE_ARCHIVE_LINES_PER_PUMP 4096
// "YYYYMMDDThhmmssmmmZ" plus the terminator.
#define HISTORY_PERSISTENCE_STAMP_CAPACITY 20

struct HistoryPersistenceMetric
{
    unsigned long long key;
    int unitKind;
    double quantity;
    double capacity;
    double presentWeight;
    char name[HISTORY_PERSISTENCE_METRIC_NAME_CAPACITY];
};

struct HistoryPersistenceRow
{
    long long loadState;
    int logicalId;
    int generation;
    int year;
    int day;
    int samples;
    int invalidSamples;
    int partial;
    int complete;
    int resourceCount;
    double weight;
    double completeScanWeight;
    int serializationIndex;
    int quantizedX;
    int quantizedZ;
    unsigned long long signature;
    char folder[HISTORY_PERSISTENCE_FOLDER_CAPACITY];
    char epoch[HISTORY_PERSISTENCE_EPOCH_CAPACITY];
    char definition[HISTORY_PERSISTENCE_DEFINITION_CAPACITY];
    HistoryPersistenceMetric resources[HISTORY_PERSISTENCE_MAX_METRICS];
};

struct HistoryPersistenceIdentity
{
    int logicalId;
    int generation;
    int serializationIndex;
    int quantizedX;
    int quantizedZ;
    unsigned long long signature;
    char definition[HISTORY_PERSISTENCE_DEFINITION_CAPACITY];
};

struct HistoryPersistenceSidecarHeader
{
    char magic[8];
    unsigned version;
    unsigned count;
    int nextLogicalId;
    unsigned reserved;
    unsigned long long checksum;
};

typedef bool (*HistoryPersistenceValidateIdentity)(const HistoryPersistenceIdentity* identity,
                                                    void* context);
// What a lane requires of a row beyond the shared format. A row that fails is skipped
// everywhere: it is not shown, it owns no day, and it does not date its session.
typedef bool (*HistoryPersistenceValidateRow)(const HistoryPersistenceRow* row);

struct HistoryPersistenceLane
{
    const char* baseDir;
    const char* directory;
    const char* kind;
    const char* idPrefix;
    const char* lineagePrefix;
    const char* lineageMagic;
    const char* ownerMagic;
    const char* identityMagic;
    int minimumUnitKind;
    int maximumUnitKind;
    HistoryPersistenceValidateIdentity validateIdentity;
    void* validateIdentityContext;
    HistoryPersistenceValidateRow validateRow;
    // The context whose folder names are being resolved, or 0 for the links as they are
    // on disk now. See HistoryPersistenceRememberSlot.
    long long loadState;
};

// What a session file says about its own age. File modification time is a
// property of the COPY, not of the session: moving the stats folder to another
// drive restamps every file and used to reorder the whole history. So a session
// is ranked by what is written inside it. File times are used for the one thing
// they alone can say - the order of sessions from before epochs carried a date -
// and only when they are shown to be the originals.
struct HistoryPersistenceSourceKey
{
    // UTC start of the session, from the epoch in the file name. Empty for files
    // written before epochs carried it; those are always older than stamped ones.
    char stamp[HISTORY_PERSISTENCE_STAMP_CAPACITY];
    // In-game day of the first and last valid row in the file, or -1.
    long long firstOrdinal;
    long long lastOrdinal;
    unsigned long long fileTime;
    // For an unstamped epoch, the machine's uptime in ms when the session started.
    unsigned long uptime;
    int hasUptime;
    int fileTimeProven; // see HistoryPersistenceSettleSourceOrder
};

// Dates one line of a session file, or returns false if the lane's own parser would not
// accept it. `line` is NUL-terminated and keeps its line ending, if it has one.
typedef bool (*HistoryPersistenceDateRow)(void* context, char* line, size_t length,
                                          const char* fileEpoch, long long* ordinal,
                                          bool* sameEpoch);

struct HistoryPersistenceArchiveReader
{
    int fileCount;
    int fileIndex;
    int currentFileRank;
    int truncated;
    int orderInferred; // see HistoryPersistenceSettleSourceOrder
    char files[HISTORY_PERSISTENCE_FILE_CAPACITY][HISTORY_PERSISTENCE_PATH_CAPACITY];
    HistoryPersistenceSourceKey keys[HISTORY_PERSISTENCE_FILE_CAPACITY];
    int replaying;
    void* file;
    unsigned char input[4096];
    unsigned long inputCount;
    unsigned long inputAt;
    size_t lineLength;
    char line[HISTORY_PERSISTENCE_LINE_CAPACITY];
};

struct HistoryPersistenceProjection
{
    int liveValid;
    int cutoffValid;
    long long cutoffOrdinal;
    int archiveSourceValid;
    int archiveSourceRank;
    int archiveMinimumValid;
    long long archiveMinimumOrdinal;
    // Replay state. The survey pass leaves one cutoff per source rank; the replay
    // pass then admits exactly the rows the survey would have, in any order.
    int replaying;
    int liveRowValid;
    long long liveRowOrdinal;
    long long sourceCutoff[HISTORY_PERSISTENCE_FILE_CAPACITY];
};

enum HistoryPersistenceSidecarState
{
    HISTORY_SIDECAR_MISSING = 0, // no file: a new lineage, or one that lost its table
    HISTORY_SIDECAR_VALID,
    HISTORY_SIDECAR_CORRUPT,     // read in full and rejected
    HISTORY_SIDECAR_UNREADABLE   // could not be read; says nothing about its content
};

bool HistoryPersistenceSafeComponent(const char* text, size_t capacity);

// --- Reused save slots (reporter thread) ----------------------------------------
// Queued rows, identity tables and buckets still open name the slot their context was
// loaded from. Overwriting that slot from another republic points its name at another
// history, and nothing collected before then may follow it there. So the slot's previous
// history is remembered for every context up to and including `through`, the one the
// overwriting save was made under; any later load of the slot is of the new save.
// `target` is a lineage or the slot's own bare folder, or "" if it could not be told, in
// which case what those contexts still write is refused rather than misplaced.
void HistoryPersistenceRememberSlot(const char* kind, const char* folder, long long through,
                                    const char* target);
// True if `folder` stood for something else in context `loadState`; `target` is what.
bool HistoryPersistenceSlotAsOf(const char* kind, const char* folder, long long loadState,
                                char* target, size_t capacity);
// A remembered bare folder was copied into a lineage of its own.
void HistoryPersistenceMoveSlot(const char* kind, const char* from, const char* to);

bool HistoryPersistenceResolveFolder(const HistoryPersistenceLane* lane, const char* folder,
                                     char* resolved, size_t capacity);
bool HistoryPersistenceAssociateSave(const HistoryPersistenceLane* lane, const char* sourceFolder,
                                     const char* destinationFolder, char* lineage, size_t capacity,
                                     long long sourceState = 0);
bool HistoryPersistenceFormatSchema1Row(const HistoryPersistenceLane* lane,
                                        const HistoryPersistenceRow* row, char* line,
                                        size_t capacity, size_t* length);
bool HistoryPersistenceParseSchema1Row(const HistoryPersistenceLane* lane, const char* line,
                                       size_t length, HistoryPersistenceRow* row);
unsigned long long HistoryPersistenceSidecarChecksum(
    const HistoryPersistenceSidecarHeader* header,
    const HistoryPersistenceIdentity* identities);
bool HistoryPersistenceLoadSidecar(const HistoryPersistenceLane* lane, const char* folder,
                                   HistoryPersistenceIdentity* identities, int identityCapacity,
                                   int* identityCount, int* nextLogicalId,
                                   HistoryPersistenceSidecarState* state = NULL);
// Move a rejected sidecar aside so the evidence survives the next save.
bool HistoryPersistenceQuarantineSidecar(const HistoryPersistenceLane* lane, const char* folder);
// Highest logical id any row in any session file of `directory` carries, whether
// or not the row still parses. Ids above `limit` cannot have been issued and are
// ignored. False if any of it could not be read, in which case *maximum is not a bound.
bool HistoryPersistenceScanMaximumId(const char* directory, char idPrefix, int limit,
                                     int* maximum);
// Without a trustworthy identity table nothing can say which building an archived row
// belongs to. The rows stay on disk, out of the charts, a rejected table is set aside,
// and *nextLogicalId is put above every id in use, so no old row can attach to a new
// building. False when that cannot be done yet - the table or a session file cannot be
// read, or the table cannot be moved - and collection has to wait and try again.
bool HistoryPersistenceIsolateIdentities(const HistoryPersistenceLane* lane, const char* folder,
                                         HistoryPersistenceSidecarState state,
                                         int* nextLogicalId);
// Raises `identities` and *nextLogicalId to what `row` proves was issued. The table can lag
// the rows, because rows go on being appended while saving the table fails. True if it did.
bool HistoryPersistenceNoteArchivedRow(HistoryPersistenceIdentity* identities, int identityCount,
                                       int* nextLogicalId, const HistoryPersistenceRow* row);
// Deletes a directory holding only files. For one this process has just created.
void HistoryPersistenceRemoveDirectory(const char* path);

// --- Identity table maintenance (reporter thread) ------------------------------
// An identity event is the authority on who owns an id. A closed row only carries
// the anchor its building had when the day CLOSED, and it can reach the reporter
// after the event that replaced that building.
//
// Both return true when the table changed. Neither ever lowers a generation.
bool HistoryPersistenceMergeIdentity(HistoryPersistenceIdentity* identities, int* identityCount,
                                     int identityCapacity, int* nextLogicalId,
                                     const HistoryPersistenceIdentity* source,
                                     int replacedLogicalId);
bool HistoryPersistenceMergeRowIdentity(HistoryPersistenceIdentity* identities,
                                        int* identityCount, int identityCapacity,
                                        int* nextLogicalId, const HistoryPersistenceRow* row);
bool HistoryPersistenceSaveSidecar(const HistoryPersistenceLane* lane, const char* folder,
                                   const HistoryPersistenceIdentity* identities, int identityCount,
                                   int nextLogicalId);
// Reporter only, one batch at a time. Stage returns false at a boundary (retry
// this row in a fresh batch) or on a bad first row (report that row as failed).
struct HistoryPersistenceBatch
{
    size_t length;
    long long loadState;
    char folder[HISTORY_PERSISTENCE_FOLDER_CAPACITY];
    char epoch[HISTORY_PERSISTENCE_EPOCH_CAPACITY];
    char canonical[HISTORY_PERSISTENCE_FOLDER_CAPACITY];
};
bool HistoryPersistenceStageRow(const HistoryPersistenceLane* lane, HistoryPersistenceBatch* batch,
                                const HistoryPersistenceRow* row);
bool HistoryPersistenceFlushRows(const HistoryPersistenceLane* lane, HistoryPersistenceBatch* batch);
void HistoryPersistenceCloseArchive(HistoryPersistenceArchiveReader* reader);
// "YYYYMMDDThhmmssmmmZ-PID-TICK-SEQUENCE": unique per session, and it sorts.
bool HistoryPersistenceFormatEpoch(char* out, size_t capacity, long long sequence);
void HistoryPersistenceReadSourceKey(const char* path, unsigned long long fileTime,
                                     HistoryPersistenceDateRow dateRow, void* context,
                                     HistoryPersistenceSourceKey* key);
// Decides whether the unstamped sessions among `keys` can be put in the order they were
// played. Each file's time must fit the uptime its session recorded, given that one
// session ended before the next began; a copied or unpacked archive does not. If they
// fit, file times order those sessions. If not, returns false and the sessions are ranked
// by the days they cover, which is a guess wherever the player went back to an older save.
bool HistoryPersistenceSettleSourceOrder(HistoryPersistenceSourceKey* keys, const char* paths,
                                         size_t pathStride, int count);
// Negative when `left` is the NEWER session.
int HistoryPersistenceCompareSources(const HistoryPersistenceSourceKey* left, const char* leftPath,
                                     const HistoryPersistenceSourceKey* right,
                                     const char* rightPath);
// Seeding is two passes over the same files. The SURVEY (what BeginArchive opens)
// walks newest first, which is the only order in which the branch projection can
// decide who owns a day. The REPLAY walks oldest first, which is the only order
// the running-total span rings accept. Loading in survey order is what used to
// drop every session but the newest from the long-range charts.
bool HistoryPersistenceBeginArchive(const HistoryPersistenceLane* lane, const char* folder,
                                    HistoryPersistenceArchiveReader* reader);
void HistoryPersistenceBeginReplay(HistoryPersistenceArchiveReader* reader,
                                   HistoryPersistenceProjection* projection);
// 1 = a line, 0 = end of this pass, -1 = a file could not be read (the next call
// moves on to the next file).
int HistoryPersistenceReadArchiveLine(HistoryPersistenceArchiveReader* reader);
void HistoryPersistenceInitProjection(HistoryPersistenceProjection* projection,
                                      int liveYear, int liveDay);
bool HistoryPersistenceProjectRow(HistoryPersistenceProjection* projection, int sourceRank,
                                  int year, int day);
bool HistoryPersistenceProjectionSelfTest(void);

#endif
