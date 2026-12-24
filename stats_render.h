// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_STATS_RENDER_H
#define TESMIO_STATS_RENDER_H

#include <stddef.h>

struct TsmHost;
struct StorageRenderBuilding;
struct MineRenderBuilding;

#define STATS_RENDER_HISTORY_DAYS 32 // Compact sparkline only; Step 3 owns longer history.
// Deliberate bounded-memory window. The reporter streams the selected archive
// range into aligned bins; neither full-history viewing nor Custom enlarges it.
#define STATS_RENDER_FULL_DAYS 96
#define STATS_RENDER_METRIC_CAPACITY 16
#define STATS_HISTORY_REPLACE_RETRY 0
#define STATS_HISTORY_REPLACE_APPLIED 1
#define STATS_HISTORY_REPLACE_STALE 2
#define STATS_UNIT_UNKNOWN 0
#define STATS_UNIT_MASS 1
#define STATS_UNIT_VOLUME 2
#define STATS_UNIT_ELECTRIC 3
#define STATS_UNIT_HEAT 4
#define STATS_UNIT_COUNT 5

// --- What the dashboard (stats_dashboard.cpp) draws with. Render thread only, and inside the
// caller's own __try: nothing here catches a fault.
struct StatsDrawSurface
{
    float dpi;
    float width; // of the screen, in pixels
    float height;
};
// False until the game has made its fonts and textures, or when this build was refused.
bool StatsDrawBegin(StatsDrawSurface* surface);
// Everything queued so far goes to the screen, so what follows covers it, text included.
void StatsDrawBarrier(void);
// Whether the batch the game had open at StatsDrawKeep, or the one of the last barrier, is still to be ended. It is
// not when a barrier did not come to its end.
bool StatsDrawBatchIsOpen(void);
// The state of the game's panel object: to be kept before the first fill, with the game's batch open, and put
// back at the end.
struct StatsDrawState { unsigned char bytes[0x34]; };
void StatsDrawKeep(StatsDrawState* state);
void StatsDrawRestore(const StatsDrawState* state);
void StatsDrawFill(float x, float y, float width, float height, const float* rgba);
// `small` is the font of the axes, 17 to the other's 22.
void StatsDrawLabel(bool small, float x, float y, unsigned long colour, const wchar_t* text);
float StatsDrawTextWidth(bool small, const wchar_t* text);
float StatsDrawLineHeight(bool small);
void StatsDrawDate(long long ordinal, wchar_t* out, size_t capacity);
void StatsDrawLine(float x, float y, float endX, float endY, float thickness, const float* rgba);
// "clothing_factory" as "Clothing Factory".
void StatsFriendlyName(const char* source, wchar_t* out, size_t capacity);
bool StatsCursor(float* x, float* y);
// The factory at `index` of those there are now. 1: it is in `out`, 0: the list is shorter,
// -1: it is being written, so ask again.
struct StatsRenderFactoryRef;
int StatsRenderCopyFactoryAt(int index, StatsRenderFactoryRef* out);

// Factories that can be opened at once. What is cached per opened panel is smaller and
// recycled; this is only the list that says which building is which factory.
#define STATS_RENDER_FACTORY_CAPACITY 1024

struct StatsRenderSeriesDescriptor
{
    int resource;
    unsigned long long resourceKey;
    int unitKind;
    float nominalRate;
    char name[64];
};

struct StatsRenderMetricValue
{
    unsigned char descriptorSlot;
    unsigned short observedDays; // days of a multi-day frame that measured this; 0 in a single day
    float quantity;
    float capacity;
};

// What held a factory back, judged a day at a time and counted. A multi-day frame carries
// the count of its days, because the average of a full week and an empty one is neither.
enum
{
    FACTORY_LIMIT_NONE = 0,
    FACTORY_LIMIT_WASTE_FULL,
    FACTORY_LIMIT_OUTPUT_FULL,
    FACTORY_LIMIT_INPUT_SHORT,
    FACTORY_LIMIT_POWER,
    FACTORY_LIMIT_WORKERS,
    FACTORY_LIMIT_IDLE,
    FACTORY_LIMIT_COUNT
};

struct StatsRenderDailyFrame
{
    int year;
    int day;
    int lastOrdinal;  // last day of a binned archive frame, 0 for a frame that is its own day
    int observedDays; // days averaged into this frame, or 0 for a single day as it closed
    int limitDays[FACTORY_LIMIT_COUNT];                  // while observedDays > 0
    // Of the FACTORY_LIMIT_INPUT_SHORT days, those on which this slot was short. One day can
    // count for several slots, so these add up to that number or more.
    int inputShortDays[STATS_RENDER_METRIC_CAPACITY];
    unsigned long long epochHash;
    int outputCount;
    int inputCount;
    int acceptedOutputCount;
    int acceptedInputCount;
    int stockInputCount;
    int stockOutputCount;
    StatsRenderMetricValue outputs[STATS_RENDER_METRIC_CAPACITY];
    StatsRenderMetricValue inputs[STATS_RENDER_METRIC_CAPACITY];
    StatsRenderMetricValue acceptedOutputs[STATS_RENDER_METRIC_CAPACITY];
    StatsRenderMetricValue acceptedInputs[STATS_RENDER_METRIC_CAPACITY];
    StatsRenderMetricValue stockInputs[STATS_RENDER_METRIC_CAPACITY];
    StatsRenderMetricValue stockOutputs[STATS_RENDER_METRIC_CAPACITY];
    float workers;
    float workersNeeded;
    float factor;
    float powerAvailability;
    float wasteFullPercent; // single day only; binned days counted in limitDays instead
    float auxiliaryElectricity;
    // Independent coverage: old archives have neither, dry days may have no quality.
    int waterDays;
    int qualityDays;
    float waterLowFlowPercent;
    float waterQualityPercent;
};
#define STATS_DAILY_WATER_HISTORY 1

struct FactoryWaterRow
{
    void* building;
    long long loadState;
    int logicalId;
    int generation;
    int year;
    int day;
    float lowFlowPercent;
    float qualityPercent; // -1 when no wet sample had a readable quality
};
// Live current-day averages (including partial days), one consistent published snapshot.
int FactoryCopyWaterConsumers(FactoryWaterRow* out, int maxOut);

struct StatsRenderFactoryRef
{
    void* building;
    long long loadState;
    int logicalId;
    int generation;
    int primaryOutputResource;
    unsigned long long primaryOutputKey;
    int primaryOutputUnit;
    int outputCount;
    int inputCount;
    StatsRenderSeriesDescriptor outputs[STATS_RENDER_METRIC_CAPACITY];
    StatsRenderSeriesDescriptor inputs[STATS_RENDER_METRIC_CAPACITY];
    FactoryWaterRow liveWater; // building == NULL if not observed
};

struct StatsRenderHistoryRequest
{
    long requestId;
    long long loadState;
    long long startOrdinal; // Negative requests the complete projected branch.
    long long endOrdinal;
    StatsRenderFactoryRef factory;
};

// Maximum number of pixels the station panel may be grown by writing window+0x250.
// The station renderer clamps every draw to `vanilla bottom + this` and the station
// hook refuses any larger write. The two MUST agree: if the renderer drew past a
// bottom the hook then refuses, the panel stays short and the lanes render over the
// game world.
//
// This is a SANITY cap on a bad write, not a layout budget. For window kinds the
// game scissors (every clicked-building panel - see StationWindowClips) drawing
// past the window's own height ceiling is exactly what raises window+0x5F8 and
// gives the panel its scrollbar, so the renderer deliberately writes its full
// content height and lets the game clip and scroll it. The cap only has to be
// comfortably above the tallest honest layout: everything expanded is ~1740 raw
// pixels at DPI 1, and the constant is not DPI-scaled, so 4000 covers high-DPI too.
#define STATS_STATION_MAX_GROW 4000.0f

void StatsRenderSetTravelUnits(float unitsPerHour, float despawnHours);
// Where the game keeps its building types, for StatsBuildingLabel.
void StatsRenderSetDefinitions(unsigned vectorRva, unsigned stride, unsigned nameOffset);
// What the player knows a building of this definition by, in the game's language, and a good by the
// name this plugin prints everywhere. A definition the game does not have now gets its own name in
// readable form.
void StatsBuildingLabel(const char* definition, wchar_t* out, size_t capacity);
bool StatsBuildingTown(const void* building, wchar_t* out, size_t cap);
void StatsResourceLabel(const char* name, wchar_t* out, size_t capacity);
// Whose job tickets may be shown: false while no republic is settled, also between a load and the first tick
// after it. Render thread. Without it there are none.
void StatsRenderSetSettledLoad(bool (*settledLoad)(long long* loadState));
// The job tickets of an office for the dashboard, as a DashboardDrillDown: route, tab, figures.
struct DoJobTicket;
int StatsJobTicketLine(void* building, int line, wchar_t* out, size_t capacity, const DoJobTicket** ticket);
void StatsRenderInit(const TsmHost* host, unsigned char* exeBase,
                     void* printLeftUnicode, void* getString);
bool StatsRenderInstall(void);
// The three shared chart entry points run inside their builder hooks' SEH.
// StatsSampleRange rejects implausible addresses; it cannot validate a page.
bool StatsRenderDrawStorageHistory(void* game, void* window,
                                   const StorageRenderBuilding* building,
                                   int interactionEnabled, float* newBottom);
// Passenger-station waiting-history variant. Reuses the storage render schema
// (StorageRenderBuilding) but plots four count series (workers / passengers /
// students / tourists) in fixed lanes and titles the block "Waiting history".
bool StatsRenderDrawStationHistory(void* game, void* window,
                                   const StorageRenderBuilding* building,
                                   int interactionEnabled, float* newBottom);
// Mine (extraction-family) variant. Always show the daily extraction sparkline;
// without full_chart, return the unchanged vanilla bottom. With it, append the
// extraction lane and total. `tooltipsEnabled` gates hover on both charts;
// `interactionEnabled` gates the larger chart's date controls.
bool StatsRenderDrawMineHistory(void* game, void* window,
                                 const MineRenderBuilding* building,
                                 int tooltipsEnabled, int interactionEnabled,
                                 float* newBottom);
// PANEL-ROUTING DIAGNOSTIC. Call from a panel-builder post-hook with the window
// pointer; logs one line per distinct (tag, primary type, subtype) subject a hook
// ever sees, up to a small cap. It answers the question a health counter cannot:
// when a panel "will not open", WHICH builder the game routed that building to.
// A hook whose counter stays at zero while another tag reports the same type is a
// routing miss, not a broken renderer. Guarded + read-only; never draws or writes.
void StatsRenderNoteWindowSubject(const char* tag, void* window);
int StatsRenderGraphState(void);
int StatsRenderInteractionState(void);
// The hook every family of panel_families.h but the power plants is drawn through: 1 in place, 0 not
// wanted, -1 refused or stood down.
int StatsRenderUniversalHookState(void);
bool StatsRenderClaimRenderThread(void);
unsigned long StatsRenderThreadId(void);
void StatsRenderPublishFactories(const StatsRenderFactoryRef* factories, int count);
void StatsRenderResetHistory(long long loadState);
void StatsRenderPublishDay(int logicalId, int generation, int resource,
                           int year, int day, double quantity);
void StatsRenderSeedDay(int logicalId, int generation, int resource,
                        int year, int day, double quantity);
// The FACTORY_LIMIT_* of one single-day frame. When that is INPUT_SHORT, bit N of
// `shortInputs` is set for every input slot N that ran short, and it is 0 otherwise.
int StatsFactoryDayLimit(const StatsRenderFactoryRef* factory, const StatsRenderDailyFrame* day,
                         unsigned* shortInputs, int missingWorkersPct = 10);
void StatsRenderPublishFrame(const StatsRenderFactoryRef* factory,
                             const StatsRenderDailyFrame* frame);
bool StatsRenderTakeHistoryRequest(StatsRenderHistoryRequest* request);
int StatsRenderReplaceHistory(const StatsRenderHistoryRequest* request,
                              long long durableStartOrdinal,
                              long long durableEndOrdinal,
                              const StatsRenderDailyFrame* frames, int count);

#endif
