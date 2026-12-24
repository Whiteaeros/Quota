// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Job tickets of road and train distribution offices (types 43 and 52): what each office has
// carried from where to where, how often, how full and how long it took.
//
// It is all observed. The game writes no such record, and what the office will do next is not
// asked. A trip is a vehicle seen standing in its office, then out, then in its office again. When it
// leaves, its job is read from its own stops (PF_V_STOPS_BEGIN): where it is to load and where to
// unload. While it is out its cargo is looked at on every office sample. Changes between
// samples can go unseen. Back home it counts if
//   - every scheduled look at it succeeded, from the first out of the office to the last,
//   - it carried one good only, and no refuse, which is a mix,
//   - its stops never named another source while it loaded, nor another destination while it carried
//     anything (stops the game has taken away say nothing), and
//   - the last look at it on the road showed less cargo than the best one, so some was unloaded.
//     (A train is no witness of that at home: the office takes its wagons away on arrival.)
// Whatever fails one of these is no trip here: vehicles on their way when a save is loaded, vehicles
// that come home as they left, or one sent out to get rid of cargo it had left, whose stops name no
// source (0x2009AE, the office's tick calls it at 0x1FFFDB). So the counts are of what is certain, and
// a little low.
//
// Trips with the same destination and good are one ticket. An office keeps the
// JOB_TICKETS_PER_OFFICE it delivered for last. They are the annex of a lane (building_lane.h), and
// what was added on a day is an event of it, so they follow the office through loads, copies of
// saves and reused save slots as its charts do. The trips of a day not yet over when the game was
// saved are lost, like every other figure of that day.

#ifndef TESMIO_DO_JOB_TICKETS_H
#define TESMIO_DO_JOB_TICKETS_H

#include "building_lane.h"

struct TsmHost;
struct PanelFamilyConfig;

#define JOB_TICKETS_PER_OFFICE 48
#define JOB_GOOD_CAPACITY 52
// Vehicles of all offices together that can be followed at the same time.
#define JOB_VEHICLES 4096
// A job nobody has driven for longer than this is history. The panels leave it out as long as
// there is another.
#define JOB_RECENT_DAYS 60

struct DoJobTicket
{
    // Definitions, as in the game's files. StatsBuildingLabel and StatsResourceLabel (stats_render.h)
    // have the words the player knows them by.
    char sourceName[LANE_DEFINITION_CAPACITY]; // latest source, not part of the key
    int sourceCount; // distinct anchors, a lower bound if moreSources
    bool moreSources;
    char destName[LANE_DEFINITION_CAPACITY];
    char resourceName[JOB_GOOD_CAPACITY];
    int sourceX, sourceZ, destX, destZ; // where they stand, in quarters of a metre
    int tripsCount;
    double totalTons;     // the most each trip had on board, less what it brought back
    double avgLoadRatio;  // of the fullest look at each trip, 0 to 1, over loadSamples; -1 without any
    double loadRatioSum;
    int loadSamples;      // trips whose room is known; fullTrips + partTrips
    int fullTrips;        // PF_FULL_LOAD_THRESHOLD of the room or more
    int partTrips;
    double totalRoundTripWorkdays; // from the office and back, over timedTrips
    int timedTrips;
    long long lastDeliveredOrdinal; // year * 365 + day on which the last one came home
};

struct DoJobTicketSnapshot // 20 KB: static storage, not the stack
{
    void* officeBuilding;
    long long loadState;
    int logicalId;
    int generation;
    int officeType; // 43 or 52
    char officeName[LANE_DEFINITION_CAPACITY];
    long long todayOrdinal;
    int ticketCount;
    DoJobTicket tickets[JOB_TICKETS_PER_OFFICE]; // only ticketCount entries, in no order
};

// An office and all of its tickets together.
struct DoJobTicketSummary
{
    void* officeBuilding;
    int logicalId;
    int officeType;
    char officeName[LANE_DEFINITION_CAPACITY];
    int ticketCount;
    int recentCount; // of them, driven in the last JOB_RECENT_DAYS days
    int tripsCount;
    double totalTons;
    double avgLoadRatio; // over loadSamples; -1 without any
    int loadSamples;
    int fullTrips;
    int partTrips;
    long long lastDeliveredOrdinal;
};

struct DoJobTicketsHealth
{
    LaneHealth lane;
    int following;                  // vehicles
    unsigned long long trips;       // counted since the start
    unsigned long long discarded;   // seen to end, and not certain enough to count
    unsigned long long overflows;   // vehicles over JOB_VEHICLES
    unsigned long long droppedDays; // a day of a ticket the disk had no time for
};

// False, and off, when it is not wanted or there is no memory for it.
bool DoJobTicketsInit(const TsmHost* host, bool enabled, const PanelFamilyConfig* config);
bool DoJobTicketsEnabled(void);

// Simulation thread, beside the PanelFamilies functions of the same names. PanelFamiliesInit has
// to have been called.
void DoJobTicketsBeginDispatch(const LaneDispatchContext* context);
void DoJobTicketsObserve(void* building, void* typeDescriptor, int type);
void DoJobTicketsRecordUnread(void* building, int type);
void DoJobTicketsEndDispatch(void);
void DoJobTicketsAbortDispatch(void);

// Reporter thread. A save is linked whether the tickets are on or off.
void DoJobTicketsReporterPump(void);
bool DoJobTicketsAssociateSave(const char* sourceFolder, const char* destinationFolder, long long sourceState);

// Any thread. Nothing is found while no save is settled: what is kept may be of the one before. That is
// known from the last tick on: between a load and its first tick `loadState` is still that of the republic
// before, so whoever shows a snapshot compares it with the load there is now (CurrentTickets, stats_render.cpp).
bool DoJobTicketsCopySnapshot(void* officeBuilding, DoJobTicketSnapshot* out);
// The offices with at least one ticket. Returns how many, at most `maxOut`.
int DoJobTicketsListActive(DoJobTicketSummary* out, int maxOut);
void DoJobTicketsGetHealth(DoJobTicketsHealth* out);

// Arithmetic only.
bool DoJobTicketIsRecent(const DoJobTicket* ticket, long long todayOrdinal);
const LaneSpec* DoJobTicketsSpec(void);
bool DoJobTicketsSelfTest(const TsmHost* host);

#endif
