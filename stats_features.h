// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_STATS_FEATURES_H
#define TESMIO_STATS_FEATURES_H

// Compile-time kill switches. Runtime-gated features also require the matching
// [features] value in stats.ini before they install hooks or touch game memory.
#define STATS_FEAT_SCHEMA_GATE 1
#define STATS_FEAT_FULL_CHART 1
#define STATS_FEAT_EPOCH_SEAM 1
#define STATS_FEAT_MULTISELECT 0
#define STATS_FEAT_UNIT_AXIS 1
#define STATS_FEAT_DATE_CONTROLS 1
#define STATS_FEAT_ACCEPTED_FLOW 1
#define STATS_FEAT_HONEST_DENOM 1
#define STATS_FEAT_STOCK 1
#define STATS_FEAT_ELECTRICITY_PROBE 1
#define STATS_FEAT_ELECTRICITY_CALIBRATION 1
#define STATS_FEAT_INTERACTION_PROBE 0
#define STATS_FEAT_COHERENCE_GUARD 1
#define STATS_FEAT_ATTENTION_CUE 0
#define STATS_FEAT_STORAGE_HISTORY 1
#define STATS_FEAT_STATION_HISTORY 1
#define STATS_FEAT_STATION_FLOW 1
#define STATS_FEAT_POWERPLANT 1
// Panels drawn through the one hook on the call that ends every window (0x721394).
#define STATS_FEAT_UNIVERSAL_PANELS 1
#define STATS_FEAT_SERVICES 1
#define STATS_FEAT_FARMS 1
#define STATS_FEAT_DISTRIBUTION 1
#define STATS_FEAT_TRASH_STANDS 1
#define STATS_FEAT_TECHNICAL 1
#define STATS_FEAT_CONSTRUCTION 1
#define STATS_FEAT_RAIL_OFFICE 1
// What road and train distribution offices have carried from where to where: do_job_tickets.h.
#define STATS_FEAT_DO_JOB_TICKETS 1
// The popup over the whole republic (stats_dashboard.h). It only reads what the others collect.
#define STATS_FEAT_DASHBOARD 1
#define STATS_FEAT_HEATINGPLANT 0
#define STATS_FEAT_WATER 1
#define STATS_FEAT_PRODLINE 0
#define STATS_FEAT_SEWAGE 0
// Read-only vehicle-registry diagnostic probe (evidence-first RE validation,
// OFF by default; see vehicle_registry_probe.h). Compile-time-in, runtime-off.
#define STATS_FEAT_VEHICLE_REGISTRY_PROBE 1
// Vehicle-side SERVED/ALIGHTINGS collector (the real feature; rides on station
// history's daily buckets). Default ON in ini, cleanly disable-able.
#define STATS_FEAT_STATION_SERVED_FLOW 1
// Adjusted-workers/day (commute-weighted alightings). Rides on the served-flow
// collector + station-history daily buckets. Default ON in ini, disable-able.
#define STATS_FEAT_STATION_ADJUSTED_WORKERS 1
// Hover tooltips on the station flow-graph lanes (native cursor via GetMouseSolid).
// Default ON in ini; cleanly disable-able, self-disables on any fault.
#define STATS_FEAT_STATION_TOOLTIPS 1
// The SAME tooltip engine on the warehouse/storage panel lanes and on the factory
// panel (Output sparkline + the Detailed chart's lanes and rows). Separate flags so
// one panel's copy can be switched off without touching the others; all three share
// one cursor/barrier/measurement arming path and one process-wide fault kill switch.
#define STATS_FEAT_STORAGE_TOOLTIPS 1
#define STATS_FEAT_FACTORY_TOOLTIPS 1
// Heating-history hover tooltips. Runtime-OFF until live validation confirms the
// heat panel's shared tooltip lifecycle is sound.
#define STATS_FEAT_HEAT_TOOLTIPS 1
// Read-only PANEL_SUBJECT diagnostic: a pure observer on the shared per-window base
// (exe+0x72EDE0) that logs one line per distinct panel subject the redraw loop opens,
// so "this panel will not open" can be told apart from "the game routed it to a
// builder we do not hook". Draws nothing, writes nothing, one atomic load per call
// once the trace is full. Default ON in ini; set panel_subject_probe = 0 to drop it.
#define STATS_FEAT_PANEL_SUBJECT_PROBE 1
// Avg bus fill (load factor: onboard / seat capacity) per station-day. Rides on
// the served-flow collector + station-history daily buckets. Default ON in ini.
#define STATS_FEAT_STATION_BUS_FILL 1
// Carried past (passengers aboard on arrival who did not alight here), per station
// visit. Rides on the served-flow collector + station-history daily buckets and
// needs NO new game reads. Default ON in ini, cleanly disable-able.
#define STATS_FEAT_STATION_CARRIED_THROUGH 1
// Read-only MINE diagnostic probe (evidence-first RE validation of MINE_STATS_RE.md
// before any mine-stats feature exists; see mine_probe.h). Rides the EXISTING
// dispatcher post-hook -- it installs no hook and never touches the extraction
// panel builder 0x7C4190. Compile-time-in, runtime-OFF by default.
#define STATS_FEAT_MINE_PROBE 1
// Read-only type-70 heating-plant offset/census probe. It rides the existing
// dispatcher and factory-family panel hooks, installs no hook, and is runtime-OFF.
#define STATS_FEAT_HEAT_PROBE 1
// Read-only V4/V5 R15 + accepted-summary attribution probe. Reuses the one
// existing transaction call-site patch; separately runtime-gated and OFF.
#define STATS_FEAT_HEAT_TRANSACTION_PROBE 1
// Slice H-1: accepted local heat generation, recipe-matched fuel consumption,
// fuel stock, staffing, and factor history. Compile-in/runtime-OFF until smoke.
#define STATS_FEAT_HEAT_HISTORY 1
// Warehouse lane culling: hide a resource lane whose stored quantity never rises
// above zero anywhere in the CURRENTLY DISPLAYED date range, so a warehouse that
// could hold forty resources and stocks three stops drawing thirty-seven flat
// zero lines. Purely a display filter - it changes nothing that is collected,
// archived or measured. Default ON in ini, cleanly disable-able.
#define STATS_FEAT_STORAGE_CULL 1
// Slice M-1: per-mine daily EXTRACTION history (collector) and the compact
// "Extraction" lane + "Total extracted" scalar on the extraction-family panel
// builder exe+0x7C4190 (renderer). Ore/gravel deposits only; forestry (deposit
// type 4) and water wells (primary type 0x5C, which share that builder) are
// gated out. Runtime-OFF by default in stats.ini until validated live.
#define STATS_FEAT_MINE_HISTORY 1

struct StatsRuntimeFeatures
{
    int fullChart;
    int epochSeam;
    int multiselect;
    int unitAxis;
    int dateControls;
    int acceptedFlow;
    int honestDenom;
    int stock;
    int electricityProbe;
    int electricityCalibration;
    int interactionProbe;
    int coherenceGuard;
    int attentionCue;
    int storageHistory;
    int storageRender;
    int storageInteraction;
    int stationHistory;
    int stationRender;
    int stationInteraction;
    int stationFlow;
    int powerplant;
    int powerTooltips;
    int universalPanelHook;
    int services;
    int serviceTooltips;
    int farms;
    int farmTooltips;
    int distributionOffice;
    int distributionTooltips;
    int trashStands;
    int trashTooltips;
    int technicalServices;
    int technicalTooltips;
    int constructionOffice;
    int constructionTooltips;
    int railOffice;
    int railTooltips;
    int doJobTickets;
    int dashboard;
    int heatingplant;
    int water;
    int waterTooltips;
    int prodline;
    int sewage;
    int vehicleRegistryProbe;
    int stationServedFlow;
    int stationAdjustedWorkers;
    int stationTooltips;
    int storageTooltips;
    int storageCullEmpty;
    int factoryTooltips;
    int heatTooltips;
    int panelSubjectProbe;
    int stationBusFill;
    int stationCarriedThrough;
    int mineProbe;
    int heatProbe;
    int heatTransactionProbe;
    int heatHistory;
    int heatRender;
    int mineHistory;
    int mineRender;
    int mineTooltips;
    int mineInteraction;
    // Milestone-0.5 reverse-engineering discovery logging. OFF by default: it is
    // 81.4% of a real session's log volume and the loader appends across
    // sessions. Gates the WRITE only - every counter behind it still updates.
    int discoveryLogging;
};

extern StatsRuntimeFeatures g_statsRuntimeFeatures;

#endif
