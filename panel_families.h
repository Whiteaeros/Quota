// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// What is recorded of power plants (type 17), of shops and public services (3, 4, 10, 22, 23,
// 24, 25), of agro-farms (9), of road and train distribution offices (43 and 52), of container
// stands (105), of technical services (49) and of construction offices (12): which fields of a
// building say it, and the eight lanes (building_lane.h) that keep it.
//
// Every offset below is one of the 2026-11-24 build. verify_rvas.py looks for it in the bytes of
// an instruction that uses it. That finds a number that moved. What the number means was read by
// hand, and no script proves it.
//
// Left out on purpose, each needing its own reading of the binary first: universities (27,
// teaching and research share one capacity), churches (21, no staff), hotels (50), attractions
// (51), prisons (76), orphanages (74), courts, police and fire stations.
//
// The train distribution office (52) has a tick (0x1E1060) and a panel (0x77D190) of its own, and the
// list of tasks of the road office (0x1FCE00, called at 0x1E1E9F). Two things are different.
//
// Its wagons belong to no locomotive. When a train is home the tick takes them off it (0x1E1A7C) and
// puts them into the yard, an object behind a storage record (0x1E1B5B), and the next job makes up
// another train from there (0x1F9510). What is left in them is moved together within the yard, not
// thrown away (0x205960). A locomotive at home is therefore as good as always empty, and "parked with
// cargo" is asked of the wagons of the yard. The game's own list of them, which its script calls
// nRailDistributionWagonsNum and Building_GetRailDistributionWagonID, is made at 0x419D60.
//
// A train on its way has all of its units in ONE list, that of the locomotive, those of an articulated
// wagon among them (0x421500 takes them out of it one by one), so nothing is followed further down.
//
// And a small order is noted elsewhere. For a truck the office lowers the percent of the stop
// (0x20035F, 0x200381); for a train it writes the share of its room into the cargo of each wagon
// (0x2018C5) and leaves the stop at 1.0 (0x201C47). Taken as the road reads it, a wagon of 60 t sent
// for 12 t would be full with 12. So the room of a train is that of whole wagons, which is also what
// the game itself counts when it picks them (0x1F97D5, 0x1FA020). The words full, part loaded and
// empty then mean the same in both offices.
//
// There are no other distribution offices: the four definitions the game ships are of type 43 or 52.
//
// Of either office, what the game would do next is not recorded either. A destination's fill, as
// its unload percent is compared with, counts goods on their way (building+0x9D0) and takes its
// divisor from how the store is shared (0x1FF195, 0x1FF452, 0x1FF529). It is worked out only
// when a vehicle is free. So there is no "below the threshold" here, only "has none".
//
// A container stand does nothing itself. Buildings connected to it (building+0x1140) add their
// waste to its containers (0x1B21D5, 0x1B2626), beyond their size if there is no room anywhere
// (0x1B2501). Vehicles take it away (0x444F10). None brings any: unloading passes over every
// container, small or big (0x6C1624). So what is added to a stand between two samples is new waste.
// What is added and taken between samples cancels out, in both numbers alike. A vehicle loads over
// many ticks, and whatever arrives in that time is missing from both.
//
// Technical services have no assignments. They serve whatever stands in their working range
// (0x194A70, kept at +0xF90), and have one place each to fetch water from and to bring sewage and
// each sort of waste to (+0xF78). Whether that place has room is worked out over all the stores
// linked with it (0x1B6B50), so nothing is recorded of it. What shows it is a loaded vehicle at
// home: the tick sends a refuse truck off as soon as there is a place for its load (0x1DF5A6), and
// a sewage truck if besides that some building waits to be emptied (0x1DEFB1, 0x1DEFBF). A water
// truck is not counted there. What is left in it waits until somebody needs water (0x1DEDAE).
//
// Construction offices: all seven definitions of type 12 the game ships, the helicopter office
// among them. It differs by its subtype (33) and nothing else that is read here: one tick (0x15E370,
// or 0x15F580 under the newer dispatch), one panel (0x7B5D30), and a helicopter that comes home is
// noted in the same field as a truck (0x702B58). A helicopter has a type for every container it can
// carry and changes it with the job (0x68C3D0), so it is taken for what it is rigged as now.
//
// Left out, as they are other types: the RAIL construction office (28, two definitions) and the
// demolition office (106; panel 0x7BC940). The rail office has a tick (0x158D60) and a panel
// (0x7B7C70) of its own, stores of its own, and sends trains. Whether its wagons go into a yard, as
// those of type 52 do, and what its list then says, has not been read.

#ifndef TESMIO_PANEL_FAMILIES_H
#define TESMIO_PANEL_FAMILIES_H

#include "building_lane.h"

#define PF_POWER_PLANT 17
#define PF_SHOP 3
#define PF_SCHOOL 4
#define PF_KINDERGARTEN 10
#define PF_KINO 22
#define PF_PUB 23
#define PF_SPORT 24
#define PF_HOSPITAL 25
#define PF_FARM 9
#define PF_FIELD 8
#define PF_DISTRIBUTION 43
#define PF_RAIL_DISTRIBUTION 52
#define PF_BORDER 20
#define PF_TRASH_STAND 105
#define PF_TECHNICAL 49
#define PF_CONSTRUCTION 12

// Also bound the live detail frames and the combined job-ticket lane.
#define PANEL_ROAD_OFFICES 256
#define PANEL_RAIL_OFFICES 128
#define PANEL_TECHNICAL_OFFICES 128

// Building. The simulation skips one with a rebuild job or the byte at +0x1198 set, and the
// window renderer gives both another panel.
#define PF_B_NAME              0x114 // inline UTF-16; a generated "Building " is not a custom name
#define PF_B_REBUILD_JOB       0x5D0
#define PF_B_DEMOLISHED        0xEA8
#define PF_B_INACTIVE          0x1198
#define PF_B_STORAGES          0x970
#define PF_B_VISITORS_BEGIN    0xBD8 // people inside and queueing, in one list
#define PF_B_VISITORS_END      0xBE0
#define PF_B_MACHINES_BEGIN    0xC70
#define PF_B_MACHINES_END      0xC78
// On a service building this float is how many people it can serve at once, given the staff
// there now. The first that many of the list above are served, the rest wait.
#define PF_B_SERVICE_PLACES    0xDDC
#define PF_B_FIELD_GROWTH      0xE38 // 0 bare, 1 ripe
#define PF_B_FARM_FIELDS_BEGIN 0xF90
#define PF_B_FARM_FIELDS_END   0xF98
// A distribution office: pointers to its assignments, each a building and a pointer to what to
// load there, followed by what to unload there (the StationDescription of the script API).
#define PF_B_ASSIGNMENTS_BEGIN 0xD38
#define PF_B_ASSIGNMENTS_END   0xD40
// The assignment itself, not one of its halves: 0 until the tick finds a connection to the building
// (0x1E0D4B, 0x1E0D83). The game makes no task of such a one (0x1FCF55, 0x1FCF5E), whatever its
// halves say.
#define PF_A_VALID             0x0
#define PF_A_BUILDING          0x08
#define PF_A_STATION           0x10
#define PF_D_ACTIVE            0x00
#define PF_D_GOODS             0x08 // the goods ticked; none means whatever the building stores
#define PF_D_UNLOAD            0xC8 // from the load half to the unload half
// Building type: teachers, doctors and engineers, beside the ordinary workers at +0xA1C.
#define PF_T_SPECIALISTS       0xA20
// Person: works in one of those posts.
#define PF_P_SPECIALIST        0x94
// Vehicle. The game shows the player's UTF-16 name if set (0x351EFF), otherwise the
// vehicle type's language-table entry (0x351F31). +0x200 of the type is its file id.
#define PF_V_NAMED             0x108
#define PF_V_NAME              0x10A
#define PF_V_NAME_CAPACITY     256
#define PF_VT_DEFINITION       0x200
#define PF_VT_NAME_ID          0x280
#define PF_V_PARENT            0x398
#define PF_V_DESTINATION       0x4F0
#define PF_V_HOME              0x4F8
#define PF_V_ROUTE_BEGIN       0x680
#define PF_V_ROUTE_END         0x688
// The same field as PF_V_DESTINATION. It is the building a vehicle stands in (nBuilding_CurrentID
// of the script API): set on arrival (0x6EB9CF), cleared when it leaves (0x6EE9CF).
#define PF_V_STANDS_IN         0x4F0
#define PF_V_TRAILERS_BEGIN    0x3A0
#define PF_V_TRAILERS_END      0x3A8
#define PF_V_CARGO_BEGIN       0x3B8 // resource, amount, share of the capacity it may take
#define PF_V_CARGO_END         0x3C0
#define PF_V_TYPE              0x1748
// The stops of its job, one description beside each building of PF_V_ROUTE_BEGIN: what to load
// there, PF_D_UNLOAD further on what to unload, laid out as an office's assignments are. Both offices
// write three: the source with only the first half active, the destination with only the second, and
// the office with neither (0x2002C0, 0x20050E, 0x2005B4; 0x201C2D, 0x201E21, 0x201EBF).
#define PF_V_STOPS_BEGIN       0x638
#define PF_V_STOPS_END         0x640
#define PF_STOP_STRIDE         0x198
// Another vehicle this one stands on, and those that stand on this one: a flatbed with an
// excavator. What is carried stands in no building of its own (0x6BDB1B, 0x6EEB0A).
#define PF_V_CARRIER           0x4A0
#define PF_V_CARRIED_BEGIN     0x488
#define PF_V_CARRIED_END       0x490
#define PF_V_PEOPLE_BEGIN      0x4A8 // on board
#define PF_V_PEOPLE_END        0x4B0
#define PF_VT_SKILLS_BEGIN     0x8630 // VEHICLESKILL of the script API, and how good it is
#define PF_VT_SKILLS_END       0x8638
#define PF_VT_SKILL_STRIDE     0x10
#define PF_VT_CLASS            0x2B8  // VEHICLETYPE of the script API
#define PF_VT_CLASS_WAGON      3
#define PF_VT_CLASS_LOCOMOTIVE 4
#define PF_VT_KIND             0x8650 // as PF_S_KIND
#define PF_VT_KIND_NONE        20     // no room of its own, as a tractor of a trailer (0x6F1E4C)
#define PF_VT_CAPACITY         0x8654 // of a kind 7, seats
// The skills that work on a building site: those the game's own table of which skill does which
// part of the work knows (0x124390; both ticks ask it, 0x165F9B and 0x16A6A0). Four more of it are
// for railways. GROUNDWORKS (19) is not in it. Every excavator the game ships has it beside 3 or 23.
#define PF_SKILL_EXCAVATOR     3  // GRAVELMINING
#define PF_SKILL_CRANE         21
#define PF_SKILL_BULLDOZER     23
#define PF_SKILL_ASPHALT       24
#define PF_SKILL_ROLLING       25
// Storage record and resource, as in storage_history.cpp.
#define PF_S_STRIDE            0xE0
#define PF_S_ALLOCATIONS       0x18
#define PF_S_CAPACITY          0x8C
#define PF_S_KIND              0x90
#define PF_S_ENTRY_STRIDE      0x10
// The yard of a store for vehicles (kind 10), or NULL. In it one entry for each that is parked, with
// the vehicle itself 0x20 into it.
#define PF_S_YARD              0xC0
#define PF_Y_ENTRIES_BEGIN     0x48
#define PF_Y_ENTRIES_END       0x50
#define PF_Y_ENTRY_STRIDE      0x28
#define PF_Y_ENTRY_VEHICLE     0x20
#define PF_S_KIND_COUNT        20
#define PF_S_KIND_PEOPLE       7
#define PF_S_KIND_WATER        15 // these two are no shelves; the shop tick skips them too
#define PF_S_KIND_SEWAGE       16
#define PF_S_KIND_REFUSE       17 // a changing mix, in a store as in a truck
#define PF_R_UNIT              0x44
#define PF_R_COEFFICIENT       0xCC
#define PF_R_COEFFICIENT_STEP  0x20
#define PF_R_UNIT_ELECTRIC     (-2) // the game prints such an amount as it is, in MWh
// Where this plugin draws the line. The numbers are the game's, the rules around them are not the
// same: the office's tick empties a vehicle at home below the first (0x1E0EE7), and passes over a
// SOURCE with less than the second (0x1FECE6). Its test of a destination is another one.
#define PF_CARGO_NONE          0.1f
#define PF_STOCK_NONE          0.04f
// A container smaller than this is one the player has not put up. The game's own number (0x14F65E).
#define PF_CONTAINER_NONE      0.0001f
// From this share of its room on, a load is a full one here. The game has no such line: it is this
// plugin's own, and the texts and tooltips say 85% as well.
#define PF_FULL_LOAD_THRESHOLD 0.85f

enum PanelFamily
{
    PANEL_FAMILY_POWER = 0,
    PANEL_FAMILY_SERVICES,
    PANEL_FAMILY_FARMS,
    PANEL_FAMILY_DISTRIBUTION,
    PANEL_FAMILY_TRASH_STANDS,
    PANEL_FAMILY_TECHNICAL,
    PANEL_FAMILY_CONSTRUCTION,
    PANEL_FAMILY_RAIL_OFFICE,
    PANEL_FAMILIES
};

enum
{
    POWER_ELECTRICITY = 0, // MWh per workday
    POWER_FUEL,            // t per workday
    POWER_FUEL_STOCK,
    POWER_STAFF,           // of the posts open at the player's limit, as in services
    POWER_ENGINEERS,
    POWER_FACTOR,
    POWER_METRICS
};

#define SERVICE_GOODS 5
enum
{
    SERVICE_STAFF = 0,
    SERVICE_SPECIALISTS,
    SERVICE_SERVED,        // of the places that were open
    SERVICE_WAITING,
    SERVICE_STOCK,         // SERVICE_GOODS of them, in the order of kServiceGoods
    SERVICE_EMPTY = SERVICE_STOCK + SERVICE_GOODS, // the share of the time that good was gone
    SERVICE_METRICS = SERVICE_EMPTY + SERVICE_GOODS
};

enum
{
    FARM_STORE = 0,
    FARM_IN_FIELDS,        // harvested and still lying there
    FARM_MACHINES_OUT,     // of the machines the farm has
    FARM_FIELD_WORKERS,
    FARM_GROWTH,           // mean over its fields, 0 to 1
    FARM_METRICS
};

// Of both kinds of office. A train counts as its locomotive.
enum
{
    OFFICE_OUT = 0,        // vehicles that do not stand in the office, of all it has
    OFFICE_LADEN,          // of those out
    OFFICE_LOAD,           // how full each vehicle of OFFICE_LADEN is, added up, of how many
    OFFICE_PARKED_LADEN,   // standing in the office with cargo, of all it has; wagons of its yard, for trains
    OFFICE_GONE,           // goods a destination has none of, of those it is to get
    OFFICE_ANY_GONE,       // the share of the time there was one
    // Of the vehicles out whose load can be told, the empty ones among them. What is neither
    // full nor part loaded is empty.
    OFFICE_FULL,           // PF_FULL_LOAD_THRESHOLD of its room or more
    OFFICE_PART,           // less than that, but some
    OFFICE_METRICS
};

enum
{
    STAND_GENERATED = 0,   // t per workday; between samples, see LaneSpec::levelAdded
    STAND_COLLECTED,
    STAND_STORED,          // t, of what all its containers are made for; it can be more
    STAND_FULL,            // the share of the time all of its containers were full
    STAND_SOME_FULL,       // or at least one, where there are several
    STAND_METRICS
};

enum
{
    TECH_OUT = 0,          // vehicles that do not stand here, of all it has
    TECH_LADEN,            // of those out that can carry water, sewage or waste
    TECH_PARKED_LADEN,     // here with sewage or waste, of all its vehicles for either
    TECH_METRICS
};

// Of each of these there may be none, which is 0 of 0 and no share at all.
enum
{
    CONSTRUCTION_OUT = 0,  // vehicles that do not stand in the office, of all it has
    CONSTRUCTION_LADEN,    // material haulers with something on board, of those out
    CONSTRUCTION_LOAD,     // as OFFICE_LOAD, of the haulers
    CONSTRUCTION_FULL,     // as OFFICE_FULL
    CONSTRUCTION_PART,
    CONSTRUCTION_BUS_FILL, // people on board of the buses out, of their seats
    CONSTRUCTION_MECHANISMS_OUT, // of the mechanisms it has
    CONSTRUCTION_METRICS
};

struct PanelFamilyConfig
{
    int enabled[PANEL_FAMILIES];
    unsigned buildingTypeDescOffset;
    unsigned typeDescTypeOffset;
    unsigned typeDescNameOffset;
    unsigned positionXOffset;
    unsigned positionZOffset;
    unsigned completionOffset;
    unsigned factorOffset;
    unsigned workersBeginOffset;
    unsigned workersEndOffset;
    unsigned workersNeededOffset;
    unsigned consumptionRecipesOffset;
    unsigned productionRecipesOffset;
    unsigned recipeEntrySize;
};

// What the transaction hook saw one building make and use on one tick.
#define PANEL_TRANSACTION_CAPACITY 32
struct PanelTransactions
{
    int known; // nothing was missed, so no entry means nothing happened
    int count;
    struct { void* resource; double produced; double consumed; } items[PANEL_TRANSACTION_CAPACITY];
};

// The names the game's own shop storages are filled from.
extern const char* const kServiceGoods[SERVICE_GOODS];

// Which family a building type belongs to, or -1.
int PanelFamilyOfType(int type);
const LaneSpec* PanelFamilySpec(int family);

// Creates the lanes that are enabled. config->enabled is what could be had.
void PanelFamiliesInit(const TsmHost* host, PanelFamilyConfig* config);
BuildingLane* PanelFamilyLane(int family); // NULL when it is off

// Simulation thread.
void PanelFamiliesBeginDispatch(const LaneDispatchContext* context);
// `transactions` is only looked at for a power plant.
void PanelFamiliesObserve(void* building, void* typeDescriptor, int type,
                          const PanelTransactions* transactions);
void PanelFamiliesRecordUnread(void* building, int type); // -1: not even the type is known
void PanelFamiliesEndDispatch(void);
void PanelFamiliesAbortDispatch(void);

// Days left under combined demand; negative when there is no measured sharing.
double PanelSharedRunway(const void* building, long long loadState);

// Live detail only, never part of a history or archive. Copy on hover: the snapshot has
// no game pointers to follow. Type labels are resolved in the current game language.
#define PANEL_STUCK_LIMIT 8
struct PanelStuckVehicle
{
    wchar_t vehicleName[PF_V_NAME_CAPACITY];
    char resourceName[64];
    double tons;
};
void PanelFamilySetSettledLoad(bool (*settledLoad)(long long*));
int PanelFamilyCopyStuckVehicles(int family, void* building, PanelStuckVehicle* out, int maxOut);

#define PANEL_EMPTY_LIMIT 8
struct PanelEmptyTarget
{
    wchar_t targetBuildingName[128];
    wchar_t resourceName[64];
    int sourcesHadStock;
};
// The flag covers all empty pairs, including those beyond the list that fits.
int PanelFamilyCopyEmptyTargets(int family, void* building, PanelEmptyTarget* out, int maxOut,
                                int* outSourcesHadStock);

// Reporter thread.
void PanelFamiliesReporterPump(void);
// Links a save for a family whether it is on or off.
bool PanelFamilyAssociateSave(int family, const char* sourceFolder, const char* destinationFolder,
                              long long sourceState);

bool PanelFamiliesSelfTest(const TsmHost* host);

// --- For whoever else looks at the same buildings (do_job_tickets.cpp). Simulation thread. The
// readers of vehicles and of a building's place ask nobody whether memory can be read, and are
// called from inside a __try.

enum PanelLoadBand { LOAD_UNKNOWN, LOAD_EMPTY, LOAD_PART, LOAD_FULL };
struct PanelLoad
{
    bool laden;         // with goods
    double fill;        // how full of them, 0 to 1, or -1
    PanelLoadBand band; // unknown for whatever cannot be told to be full, part loaded or empty
    bool hauler;        // there is a known room for goods, and none of it is for refuse
    bool other;         // something is on board that is no goods, such as an excavator
    bool mixed;         // refuse, or two goods at once
    const void* good;   // the one on board, or the first of several
    double amount;      // of that one, in the whole consist
};
// The building and what it is, or why it is not to be looked at further: LANE_SAMPLED, and
// everything of `sample` but its values, when it is. False readings are LANE_UNREADABLE.
LaneOutcome PanelIdentify(const void* building, const void* typeDescriptor, int type, LaneSample* sample);
// The immediately preceding office observation can supply the tickets, too.
// Only valid on the simulation thread, until the next PanelFamiliesObserve.
struct PanelVehicle
{
    const void* vehicle;
    bool home;
    PanelLoad load; // valid only for a complete fleet sample
};
void PanelShareFleet(bool enabled);
LaneOutcome PanelTicketOffice(const void* office, const void* typeDescriptor, int type,
                              LaneSample* sample, const PanelVehicle** vehicles,
                              int* count, int* out, bool* loadsKnown);
bool PanelReadLoad(const void* vehicle, int officeType, PanelLoad* load);
// The definition of a building and where it stands, in quarters of a metre.
bool PanelReadPlace(const void* building, char (&definition)[LANE_DEFINITION_CAPACITY], int* qx, int* qz);

#endif
