// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "tsm_abi.h"
#include "stats_localization.h"
#include "stats_module.h"

#define STATS_TEXT_CAPACITY 512
// Each file is bounded independently, including the legacy bilingual file.
#define STATS_TABLE_CAPACITY 262144
#define STATS_LANGUAGE_OBJECT_RVA 0x9E15A0

// C3D_LANGUAGE string 301 in media_soviet/soviet*.btf, Steam 2026-11-24.
// All 20 are distinct (including 页 vs 頁); the Ukrainian i really is ASCII.
// The code also serves as the filename allowlist. Index 0 means pending detection.
struct Language { const char* code; const wchar_t* probe; };
static const Language kLanguages[] = {
    { "auto", NULL },
    { "en", L"Next page" },
    { "ru", L"Следующая страница" },
    { "pl", L"Następna strona" },
    { "de", L"Nächste Seite" },
    { "zh_cn", L"下一页" },
    { "zh_tw", L"下一頁" },
    { "cs", L"Další strana" },
    { "sk", L"Nasledujúca strana" },
    { "fr", L"Page suivante" },
    { "es", L"Página siguiente" },
    { "it", L"Pagina successiva" },
    { "pt_br", L"Próxima página" },
    { "hu", L"Köv. oldal" },
    { "tr", L"Sonraki sayfa" },
    { "uk", L"Наступна сторiнка" },
    { "bg", L"Следваща страница" },
    { "ro", L"Pagina următoare" },
    { "sr", L"Следећа страна" },
    { "ja", L"次のページ" },
    { "ko", L"다음 페이지" },
};
static const int kEnglishLanguage = 1;

static const TsmHost* g_host;
static unsigned char* g_exeBase;
static StatsGetString g_getString;
static SRWLOCK g_languageLock = SRWLOCK_INIT;
static LONG g_resolvedLanguage;

// One active table, never mutated once published. A reader can keep its previous
// snapshot alive across a reload without holding the lock while drawing.
struct Translation
{
    LONG readers;
    wchar_t text[STATS_TEXT_COUNT][STATS_TEXT_CAPACITY];
};
static Translation* g_table;

static void ReleaseTable(Translation* table)
{
    if (table && InterlockedDecrement(&table->readers) == 0) free(table);
}

struct TranslationReader
{
    Translation* table = NULL;
    TranslationReader() = default;
    TranslationReader(const TranslationReader&) = delete;
    TranslationReader& operator=(const TranslationReader&) = delete;
    ~TranslationReader() { ReleaseTable(table); }
};
static thread_local TranslationReader g_reader = {};

static const char* const kKeys[STATS_TEXT_COUNT] = {
    "heat_generated", "heating_history", "throughput", "fuel_consumed",
    "fuel_storage", "fuel_stock", "staffing_factor", "collecting",
    "history_unavailable", "latest_complete_day", "no_complete_day",
    "workers_present", "production_factor", "fuel", "gj_per_workday",
    "tonnes_per_workday", "tonnes", "workers", "heat.generated",
    "heat.fuel_consumed", "heat.fuel_stock", "heat.workers_present",
    "heat.production_factor",
    "month_1",
    "month_2",
    "month_3",
    "month_4",
    "month_5",
    "month_6",
    "month_7",
    "month_8",
    "month_9",
    "month_10",
    "month_11",
    "month_12",
    "point_value",
    "point_average",
    "point_missing",
    "point_filled",
    "limit_main",
    "limit_none",
    "limit_output",
    "limit_input",
    "limit_inputs",
    "limit_power",
    "limit_workers",
    "limit_idle",
    "limit_counts",
    "limit_by_input",
    "limit_waste",
    "limit_waste_count",
    "dash_alert_waste_full",
    "dash_advice_waste_full",
    "dash_limit_waste",
    "empty_now",
    "empty_stock",
    "goods_empty",
    "factory_water_supply",
    "factory_water_quality",
    "factory_water_supply_tip",
    "factory_water_quality_tip",
    "stuck_now",
    "stuck_vehicle",
    "factory.limit",
    "storage_most_empty",
    "storage_most_full",
    "storage_never",
    "storage_page",
    "storage_lane_days",
    "storage.summary",
    "runway",
    "runway_shared",
    "runway_idle",
    "heat.runway",
    "day_averages",
    "latest_average",
    "period_shown",
    "lanes_hidden",
    "extraction",
    "water_history",
    "sewage_history",
    "water_processed",
    "sewage_processed",
    "m3_per_day",
    "water_summary",
    "water.processed",
    "water.workers",
    "water.factor",
    "power_history",
    "electricity_generated",
    "mwh_per_workday",
    "engineers_present",
    "percent",
    "power_summary",
    "power.electricity",
    "power.fuel",
    "power.stock",
    "power.staff",
    "power.factor",
    "shop_history",
    "pub_history",
    "culture_history",
    "sport_history",
    "school_history",
    "kindergarten_history",
    "hospital_history",
    "goods_heading",
    "visitors_heading",
    "staff_heading",
    "good_food",
    "good_meat",
    "good_clothes",
    "good_electronics",
    "good_alcohol",
    "goods_lane",
    "goods_most_gone",
    "goods_never_gone",
    "being_served",
    "waiting",
    "people",
    "staff_present",
    "teachers_present",
    "doctors_present",
    "service_summary",
    "service.staff",
    "service.specialists",
    "service.served",
    "service.waiting",
    "service.goods",
    "farm_history",
    "crops_heading",
    "fields_heading",
    "crops_in_store",
    "crops_in_fields",
    "crop_growth",
    "machines_out",
    "machines",
    "field_workers",
    "farm_summary",
    "farm.store",
    "farm.fields",
    "farm.machines",
    "farm.workers",
    "farm.growth",
    "distribution_history",
    "vehicles_heading",
    "destinations_heading",
    "vehicles_out",
    "vehicles",
    "out_with_cargo",
    "vehicle_load",
    "parked_with_cargo",
    "destinations_out",
    "goods",
    "time_out",
    "distribution_summary_parked",
    "distribution_summary_gone",
    "distribution_summary",
    "distribution.out",
    "distribution.laden",
    "distribution.load",
    "distribution.parked",
    "distribution.gone",
    "distribution.any_gone",
    "trash_history",
    "trash_heading",
    "containers_heading",
    "trash_generated",
    "trash_collected",
    "trash_stored",
    "stand_full",
    "stand_some_full",
    "stand_summary_full",
    "stand_summary_some_full",
    "stand_summary",
    "trash.generated",
    "trash.collected",
    "trash.stored",
    "trash.full",
    "trash.some_full",
    "technical_history",
    "out_with_load",
    "parked_with_waste",
    "technical_summary_parked",
    "technical_summary",
    "technical.out",
    "technical.laden",
    "technical.parked",
    "full_loads",
    "part_loads",
    "load_split",
    "distribution_loads",
    "distribution.full",
    "distribution.part",
    "construction_history",
    "haulers_heading",
    "crew_heading",
    "bus_seats",
    "mechanisms_out",
    "mechanisms",
    "construction_summary",
    "construction_buses",
    "construction_mechanisms",
    "construction_loads",
    "construction.out",
    "construction.laden",
    "construction.load",
    "construction.full",
    "construction.part",
    "construction.buses",
    "construction.mechanisms",
    "rail_history",
    "trains_heading",
    "trains_out",
    "trains",
    "train_load",
    "wagons",
    "rail_summary_parked",
    "rail_summary",
    "rail_loads",
    "rail.out",
    "rail.laden",
    "rail.load",
    "rail.full",
    "rail.part",
    "rail.parked",
    "job_routes",
    "job_routes_plain",
    "job_ticket",
    "job_sources",
    "job_ticket_numbers",
    "job_row_route",
    "job_row_numbers",
    "job_row_trips",
    "job_row_trip",
    "job_button",
    "job.routes",
    "dash_title",
    "dash_tab_alerts",
    "dash_tab_logistics",
    "dash_tab_production",
    "dash_tab_civic",
    "dash_tab_settings",
    "dash_filter_all",
    "dash_filter_critical",
    "dash_filter_warning",
    "dash_filter_road",
    "dash_filter_rail",
    "dash_filter_co",
    "dash_filter_tech",
    "dash_filter_factories",
    "dash_filter_mines",
    "dash_filter_power",
    "dash_filter_heat",
    "dash_filter_water",
    "dash_filter_totals",
    "dash_filter_trash",
    "dash_filter_shops",
    "dash_filter_services",
    "dash_filter_stations",
    "dash_empty_filter",
    "dash_resource",
    "dash_producers",
    "dash_last_day",
    "dash_last_week",
    "dash_last_month",
    "dash_periods",
    "dash_top",
    "dash_recorded",
    "dash_electricity",
    "dash_crops",
    "dash_crop_note",
    "job_row_hint",
    "dash_prev",
    "dash_next",
    "dash_back",
    "dash_page",
    "dash_jobs",
    "dash_healthy",
    "dash_nothing",
    "dash_unsettled",
    "dash_alert_count",
    "dash_building_count",
    "dash_jump_hint",
    "dash_read_only",
    "dash_critical",
    "dash_warning",
    "dash_col_level",
    "dash_col_building",
    "dash_col_problem",
    "dash_col_type",
    "dash_col_out",
    "dash_col_loads",
    "dash_col_parked",
    "dash_col_stockouts",
    "dash_col_output",
    "dash_col_factor",
    "dash_col_limit",
    "dash_col_in",
    "dash_col_away",
    "dash_col_state",
    "dash_type_office",
    "dash_type_rail_office",
    "dash_type_construction",
    "dash_type_technical",
    "dash_type_factory",
    "dash_type_mine",
    "dash_type_power",
    "dash_type_heat",
    "dash_type_water",
    "dash_type_sewage",
    "dash_type_farm",
    "dash_type_stand",
    "dash_type_shop",
    "dash_type_service",
    "dash_type_station",
    "dash_alert_parked",
    "dash_alert_wagons",
    "dash_alert_waste",
    "dash_alert_gone",
    "dash_alert_full",
    "dash_alert_some_full",
    "dash_alert_runway",
    "dash_alert_no_fuel",
    "dash_alert_input",
    "dash_alert_inputs",
    "dash_alert_workers",
    "dash_alert_power",
    "dash_alert_sold_out",
    "dash_alert_crowded",
    "dash_alert_gave_up",
    "dash_why_time",
    "dash_why_parked",
    "dash_why_fleet",
    "dash_why_runway",
    "dash_why_idle",
    "dash_why_dry",
    "dash_why_short",
    "dash_why_power",
    "dash_why_queue",
    "dash_why_station",
    "dash_advice_parked",
    "dash_advice_wagons",
    "dash_advice_waste",
    "dash_advice_gone",
    "dash_advice_full",
    "dash_advice_runway",
    "dash_advice_no_fuel",
    "dash_advice_input",
    "dash_advice_workers",
    "dash_advice_power",
    "dash_advice_sold_out",
    "dash_advice_crowded",
    "dash_advice_gave_up",
    "dash_line_days",
    "dash_line_out",
    "dash_line_trains",
    "dash_line_loads",
    "dash_line_parked",
    "dash_line_wagons",
    "dash_line_gone",
    "dash_line_buses",
    "dash_line_mechanisms",
    "dash_line_output",
    "dash_line_output_day",
    "dash_line_staff",
    "dash_line_fuel",
    "dash_line_trash",
    "dash_line_stored",
    "dash_line_full",
    "dash_line_served",
    "dash_line_sold_out",
    "dash_line_station",
    "dash_line_farm",
    "dash_line_growth",
    "dash_limit_inputs",
    "dash_limit_workers",
    "dash_limit_power",
    "dash_limit_output",
    "dash_limit_idle",
    "dash_fuel_days",
    "dash_no_fuel",
    "dash_in_store",
    "dash_stand_state",
    "dash_tonnes",
    "dash_cubic",
    "dash_mwh",
    "dash_gj",
    "dash_trash_total",
    "dash_trash_full",
    "dash_trash_unmeasured",
    "dash_trash_none",
    "dash_town",
    "dash_crit",
    "dash_warn",
    "dash_generated",
    "dash_collected",
    "dash_full",
    "dash_consumer",
    "dash_low_flow",
    "dash_quality",
    "dash_flow",
    "dash_demand",
    "dash_route",
    "dash_cargo",
    "dash_avg",
    "dash_fill",
    "dash_cycle",
    "dash_split",
    "dash_trash_help",
    "dash_water_help",
    "dash_service_help",
    "dash_station_help",
    "dash_fleet_help",
    "dash_rail_help",
    "dash_plant_help",
    "dash_targets",
    "dash_no_stock",
    "dash_stock",
    "dash_trend_waste",
    "dash_trend_flow",
    "dash_trend_low",
    "dash_trend_rate",
    "dash_factory_days",
    "dash_floor",
    "dash_short",
    "dash_runway",
    "dash_overflow",
    "dash_do_empty",
    "dash_shop",
    "dash_gave_up",
    "dash_language",
    "dash_jump",
    "dash_hide",
    "dash_save",
    "dash_reset",
    "dash_saved",
    "dash_restored",
    "dash_unsaved",
    "dash_write_error",
    "dash_waiting",
    "dash_served",
    "dash_abandoned",
    "dash_bus_fill",
    "dash_missing_workers",
    "dash_filter_muted",
    "dash_col_mute",
    "dash_alert_count_muted",
    "dash_muted_count",
    "dash_mute_tip",
    "dash_unmute_tip",
};

static const wchar_t* const kEnglish[STATS_TEXT_COUNT] = {
    L"Heat generated", L"Heating history", L"Output", L"Fuel consumed",
    L"Fuel storage", L"Fuel stock", L"Staff & output", L"Collecting...",
    L"History unavailable", L"(latest complete day)", L"No full day of data yet",
    L"Workers present", L"Output rate", L"Fuel", L"GJ/day", L"t/day",
    L"t", L"workers",
    L"Heat produced per day (not delivered). Follows weather demand, so low output on warm days is normal. Low output in winter points to fuel or staff.",
    L"Fuel burned per day. Rises and falls directly with heat output. Use this to size fuel deliveries; a drop means lower output.",
    L"Fuel at the plant and in directly connected stores (daily average). A steady drop means deliveries are falling behind. At zero, heating stops.",
    L"Workers actually on site (daily average). Too few workers cap output even with full fuel \x2014 check nearby housing or bus lines.",
    L"Plant output rate (0-100%). Low rates in warm weather are normal. A low rate in winter means a problem \x2014 check fuel first, then staff.",
    L"January",
    L"February",
    L"March",
    L"April",
    L"May",
    L"June",
    L"July",
    L"August",
    L"September",
    L"October",
    L"November",
    L"December",
    L"{0}: {1}",
    L"{0} - {1}: avg {2} ({3} of {4} days recorded)",
    L"{0}: no full day data",
    L"{0}: no data (shown as {1})",
    L"Bottleneck: {0} ({1} of {2} days)",
    L"No bottleneck on {0} of {1} days",
    L"output storage full",
    L"low on {0}",
    L"low inputs",
    L"power cuts",
    L"too few workers",
    L"idle",
    L"Days: full {0}, low input {1}, power {2}, workers {3}, idle {4}, clear {5}.",
    L"Short inputs (days): {0}.",
    L"Waste full",
    L"Waste full: {0} days.",
    L"Waste full ({0}/{1} days)",
    L"Waste full \x2014 clear trash to restore output. Increase pickups or connect a store with room for this waste.",
    L"Waste full {0}/{1} d",
    L"Empty destinations now:",
    L"Sources had stock \x2014 add vehicles or check traffic",
    L"Empty: {0}%",
    L"Water supply",
    L"Water quality",
    L"Share of time the tank could cover one step at full demand and required quality. Dips indicate a shortage, not measured pipe flow.",
    L"Average quality in the factory tank while it held water. A gap means no reading.",
    L"Stuck vehicles:",
    L"{0} ({1} t {2})",
    L"First issue each day: waste full for >5% of the day, output >=95% full, inputs <10% of daily need, power out >5% of the day, workers <90%, or no output. Check waste pickup first if waste is full.",
    L"Most often empty: {0}, {1}% of days",
    L"Most often full: {0}, {1}% of days",
    L"No good stayed empty or full all day",
    L"Goods {0}-{1} of {2}",
    L"Empty {0} d, full {1} d (of {2} days).",
    L"Highlights which goods stayed empty (0.0 t daily average) or full (>=95% of allocated space) most often. Empty goods need more supply; full goods need pickup.",
    L"Fuel for ~{0} days: {1} t stored, {2} t burned per day",
    L"Fuel for {0} days (shared)",
    L"{0} t fuel stored, none burned in last {1} days",
    L"Estimated days of fuel left: latest stock divided by recent daily burn (up to 7 days). Cold snaps burn faster, and fuel in transit is not counted.",
    L"{0} - {1}-day averages",
    L"(latest {0}-day average)",
    L"Shown: {0} - {1} ({2}-day averages)",
    L"+{0} more - not enough room",
    L"Extraction",
    L"Water treatment history",
    L"Sewage treatment history",
    L"Water processed",
    L"Sewage processed",
    L"m3/day",
    L"Latest: {0} m3/day ({1}-day avg: {2} m3/day)",
    L"Volume treated per day (daily average). With no incoming water, 0 is normal. Water quality is not tracked.",
    L"Workers actually on site (daily average). Too few workers cut output rate \x2014 add nearby housing or bus lines.",
    L"Plant output rate (0-100%). Drops if workers, chemicals, or power are missing. High rate with low flow just means low demand.",
    L"Power plant history",
    L"Power output",
    L"MWh/day",
    L"Engineers present",
    L"%",
    L"Latest: {0} MWh/day ({1}-day avg: {2})",
    L"Power fed to the grid per day. Follows grid demand, so low output when demand is low is normal. Check fuel and staff if brownouts occur.",
    L"Fuel burned per day. Use this to plan deliveries; idle plants can still burn fuel if generated power has nowhere to go.",
    L"Fuel at the plant and in directly connected stores (daily average). If stocks keep falling, increase deliveries before fuel runs out.",
    L"Staff on site (daily average) out of max slots. Workers and engineers fill separate slots \x2014 shortages cap output.",
    L"Plant output rate (0-100%). Drops from low staff, low fuel, weak wind/sun, or when the grid needs less power.",
    L"Shop history",
    L"Pub history",
    L"Culture history",
    L"Sports ground history",
    L"School history",
    L"Kindergarten history",
    L"Hospital history",
    L"Goods in stock",
    L"Visitors",
    L"Staff",
    L"Food",
    L"Meat",
    L"Clothes",
    L"Electronics",
    L"Alcohol",
    L"{0}: {1} t stored, empty {2}% of day",
    L"Most empty: {0} ({1}% of last {2} days)",
    L"Nothing ran out in the last {0} days",
    L"Being served",
    L"Waiting",
    L"people",
    L"Staff present",
    L"Teachers present",
    L"Doctors present",
    L"Latest day: {0} of {1} served, {2} waiting",
    L"Staff on site (daily average) out of max slots. Fewer staff means fewer open visitor slots and longer queues.",
    L"University-educated staff on site (daily average). The building runs at whichever group is shorter \x2014 regular staff or specialists.",
    L"Visitors being served at the same time (daily average), out of slots your staff can keep open. Not total daily visits.",
    L"People waiting for an open slot (daily average). If this stays above 0, add staff or build a second one.",
    L"Thick line: daily average stock (t). Thin red line: % of day completely empty (top = 100%). When empty, citizens leave unserved \x2014 check your supply office.",
    L"Farm history",
    L"Crops",
    L"Fields and machines",
    L"In farm storage",
    L"Left in fields",
    L"Crop growth",
    L"Machines on a job",
    L"machines",
    L"Field workers",
    L"Latest day: {0}/{1} t in storage, {2} t left in fields",
    L"Crops in farm storage (daily average). If this fills up, trucks stop hauling and crops stay in the fields.",
    L"Harvested crops still sitting in fields (daily average). A leftover pile means too few trucks or a full farm storage.",
    L"Farm vehicles out working (daily average) out of total fleet. Returning vehicles count as back at the farm.",
    L"Workers harvesting or sowing by hand (daily average). Use farm vehicles to replace manual labor.",
    L"Average crop maturity across fields (0% bare soil, 100% ready to harvest). Resets to 0% after harvest; 1y shows seasons.",
    L"Distribution history",
    L"Vehicles",
    L"Destinations",
    L"Vehicles out",
    L"vehicles",
    L"Out with cargo",
    L"Avg fill when loaded",
    L"Parked with cargo",
    L"Empty goods",
    L"goods",
    L"Time any good empty",
    L"Latest day: {0} of {1} vehicles stuck parked with cargo",
    L"Latest day: targets empty {0}% of day ({1} of {2} goods)",
    L"Latest day: {0} of {1} vehicles out ({2}% carrying cargo)",
    L"Vehicles away from the office (daily average) out of total fleet, including return trips. Near 100% means this office needs more trucks.",
    L"% of active vehicles carrying cargo (daily average). Pickup and return legs are empty, so very low % means long empty drives.",
    L"How full loaded vehicles are (daily average). Low % means trucks are too large or a target's unload % is set too high, causing tiny runs.",
    L"Vehicles parked at the office still holding cargo (>=0.1 t). If this stays above 0, targets are full or none accept that good \x2014 raise unload % or add storage.",
    L"Average number of assigned goods sitting empty (<0.04 t) at destinations. Check if sources are empty first; if not, add trucks.",
    L"% of the day when at least one destination was completely out of a supplied good. Check sources first, then fleet capacity.",
    L"Trash history",
    L"Trash",
    L"Containers",
    L"Trash generated",
    L"Trash collected",
    L"Trash in containers",
    L"Time all containers full",
    L"Time any container full",
    L"Latest day: all full {0}% of day, {1} t/day new trash",
    L"Latest day: some full {0}% of day, {1} t/day new trash",
    L"Latest day: {0} t/day new, {1} t/day cleared, {2}% full",
    L"Estimated new trash added per day, measured from container fill increases. Slightly low during long pickups; compare with Collected.",
    L"Estimated trash hauled away per day. If this stays below Generated, containers will overflow \x2014 add more refuse trucks.",
    L"Trash sitting in this stand (daily average) out of capacity. Can exceed 100% when nearby buildings dump into a full stand.",
    L"% of the day when every container here was full. Overflow hurts health and happiness \x2014 add refuse trucks or stands.",
    L"% of the day when at least one container was full. With sorted waste, one type (like bio or plastic) can overflow alone.",
    L"Technical services history",
    L"Out with load",
    L"Parked with waste",
    L"Latest day: {0} of {1} trucks stuck parked with waste",
    L"Latest day: {0} of {1} vehicles out ({2}% trucks loaded)",
    L"Vehicles away from the office (daily average) out of total fleet, including snowplows and return trips. Near 100% means overloaded.",
    L"% of active water, sewage, and waste trucks carrying a load (>=0.1 t). Excludes snowplows; pickup and return legs are normally empty.",
    L"Trucks parked at the office still holding sewage or waste (>=0.1 t). If this stays high, the assigned dump or treatment plant is full, missing, or unreachable.",
    L"Full loads",
    L"Part loads",
    L"Full {0}%, part {1}%, empty {2}%",
    L"Vehicles out: {0}% full (85%+), {1}% partial, {2}% empty",
    L"% of active vehicle time spent carrying a full load (>=85% capacity). Higher means efficient hauling; counts travel time, not trips.",
    L"% of active vehicle time spent with a partial load (0.1 t to 85% full, including loading/unloading). High % means oversized trucks or frequent small top-ups.",
    L"Construction office history",
    L"Material haulers",
    L"Workers and mechanisms",
    L"Bus seats filled",
    L"Mechanisms out",
    L"mechanisms",
    L"Latest day: {0} of {1} vehicles out",
    L", buses {0}% full",
    L", {0} of {1} mechanisms out",
    L"Haulers out: {0}% full (85%+), {1}% partial, {2}% empty",
    L"All vehicles away from this office (daily average): haulers, buses, and mechanisms, including return trips. Near 100% means busy.",
    L"% of active material haulers carrying cargo (daily average). Driving to pickup and back home is empty; low % means long empty runs.",
    L"How full loaded haulers are (daily average). Small final deliveries to finish a site are normal; very low % means oversized trucks.",
    L"% of active hauler time spent with a full load (>=85% capacity). Higher means efficient deliveries; counts time out, not trips.",
    L"% of active hauler time spent partially loaded (0.1 t to 85%, including loading/unloading on site). High % means waiting on sites or small orders.",
    L"% of seats filled on active buses (daily average, including empty return legs). Very low % means empty bus stops or oversized buses.",
    L"Excavators, cranes, pavers, and rollers away from the office (daily average). Includes travel and waiting on site, not just active work.",
    L"Train distribution history",
    L"Trains",
    L"Trains out",
    L"trains",
    L"Avg fill when loaded",
    L"wagons",
    L"Latest day: {0} of {1} yard wagons stuck with cargo",
    L"Latest day: {0} of {1} trains out ({2}% carrying cargo)",
    L"Trains out: {0}% full (85%+), {1}% partial, {2}% empty",
    L"Trains away from this office (daily average) out of total locomotives, including return trips. Near 100% means add locomotives.",
    L"% of active trains carrying cargo (daily average). Pickup and return legs are empty; very low % means long empty runs.",
    L"How full loaded trains are across their wagons (daily average). Low % means trains are sent for small orders \x2014 lower target unload %.",
    L"% of active train time spent with a full load (>=85% wagon capacity). Higher means efficient trains; counts time, not trips.",
    L"% of active train time spent partially loaded (0.1 t to 85%, including loading/unloading). High % means trains are longer than orders need.",
    L"Uncoupled yard wagons sitting with leftover cargo (>=0.1 t). Usually picked up by the next train; if stuck, targets are full or none accept that good.",
    L"Jobs: {0}, lowest fill: {1} ({2}, {3}%, {4} trips)",
    L"Jobs: {0}, {1} trips",
    L"{0}, {1} (from {2}):",
    L"{0} sources",
    L"{0} trips, avg {1} t ({2}% full: {3} full / {4} part), {5} d round-trip",
    L"From: {0}",
    L"{0} \x00B7 avg {1} t ({2}% full, {3} full / {4} part) \x00B7 avg {5} d",
    L"{0} \x00B7 {1} trips",
    L"{0} \x00B7 {1} trip",
    L"Tickets",
    L"Completed trips by destination and cargo. Fill is the peak load per trip (full from 85%). Jobs idle over 60 days are hidden if others are active.",
    // The dashboard.
    L"Republic dashboard",
    L"Alerts",
    L"Logistics",
    L"Production",
    L"Civic & waste",
    L"Settings",
    L"All",
    L"Critical",
    L"Warning",
    L"Truck DO",
    L"Rail DO",
    L"Constr.",
    L"Tech",
    L"Factories",
    L"Mines",
    L"Power",
    L"Heat",
    L"Water",
    L"Totals",
    L"Trash",
    L"Shops",
    L"Services",
    L"Stations",
    L"No matches in this group.",
    L"Resource",
    L"Producers",
    L"1d (t*)",
    L"7d (t*)",
    L"30d (t*)",
    L"Last day / 7 days / 30 days: {0} / {1} / {2}",
    L"Top producers over 30 days (recorded days only):",
    L"* Tonnes unless marked. A dash means no recorded data.",
    L"Electricity",
    L"Crops (est.)",
    L"Estimate: increases in crops in store and in fields combined. Shipments can hide harvests.",
    L"Peak load per trip (full from 85%). Cycle includes return. Last delivery: {0}.",
    L"< Prev",
    L"Next >",
    L"< Back",
    L"Page {0}/{1}",
    L"Jobs",
    L"No active alerts \x2014 all tracked buildings look healthy.",
    L"No data yet \x2014 updates after the first full day.",
    L"Waiting for the republic to load.",
    L"{0} critical, {1} warnings",
    L"{0} buildings",
    L"Click a row to see the building",
    L"Mouse clicks are off: the key turns the pages",
    L"CRITICAL",
    L"WARNING",
    L"Level",
    L"Building",
    L"Problem",
    L"Type",
    L"Out %",
    L"Load %",
    L"Stuck cargo",
    L"Empty %",
    L"Output",
    L"Rate",
    L"Issue / fuel",
    L"New / served",
    L"Out / waiting",
    L"State",
    L"Truck DO",
    L"Rail DO",
    L"Constr.",
    L"Technical",
    L"Factory",
    L"Mine",
    L"Power",
    L"Heating",
    L"Water",
    L"Sewage",
    L"Farm",
    L"Containers",
    L"Shop",
    L"Service",
    L"Station",
    L"{0} of {1} vehicles stuck with cargo",
    L"{0} of {1} wagons stuck with cargo",
    L"{0} of {1} trucks stuck with waste",
    L"Targets ran out of goods {0}% of day",
    L"All containers full {0}% of day",
    L"Container full {0}% of day",
    L"Only {0} days of fuel left",
    L"Out of fuel",
    L"Low on {0} ({1}/{2} days)",
    L"Low on inputs ({0}/{1} days)",
    L"Too few workers ({0}/{1} days)",
    L"Power cuts ({0}/{1} days)",
    L"{0} empty {1}% of day",
    L"{0} waiting (only {1} slots)",
    L"{0}% gave up waiting ({1}/day)",
    L"{0}: at least {1}% of the time.",
    L"{0}: average parked with cargo {1} or more.",
    L"{0}: {1}% parked with cargo (threshold {2}%).",
    L"{0}: below {1} days of fuel at recent usage.",
    L"{0}: no fuel in stock, but none used recently.",
    L"{0}: no fuel in stock despite recent use.",
    L"{0}: average output {1}% (below {2}%). Affected: {3}% of days (threshold {4}%, minimum {5} days).",
    L"{0}: cuts on {1}% of days (threshold {2}%, minimum {3} days).",
    L"{0}: at least {1} waiting and at least {2}% of available places.",
    L"{0}: at least {1}% gave up and at least {2} people per day.",
    L"Targets are full or none accept this cargo. Add an unload target or raise target unload %.",
    L"The next train should clear these wagons. If they stay stuck, targets are full or none accept the good.",
    L"Assigned dump or treatment plant is full, missing, or unreachable. Assign a new one.",
    L"Check if pickup sources are empty first. If sources have stock, add more or larger trucks.",
    L"Trash is piling up faster than pickups. Add refuse trucks, more containers, or a closer office.",
    L"Fuel deliveries lag behind recent burn. Add delivery capacity now.",
    L"Plant is dry and cannot run. Send fuel immediately.",
    L"Input stock fell below 10% of daily need. Check supply deliveries or production.",
    L"Fewer than 90% of worker slots were filled. Check nearby housing or transit lines.",
    L"Power dropped below 95% uptime. Check substation load, lines, or generation.",
    L"Citizens leave empty-handed. Check the supplying office or increase unload %.",
    L"Add staff to open more slots. If staff is full, build a second building.",
    L"Riders waited too long and left. Add vehicles or higher-capacity buses to the line.",
    L"Latest: {0} (avg of {1} days in last week)",
    L"Vehicles out: {0} of {1}",
    L"Trains out: {0} of {1}",
    L"Full/part/empty",
    L"Parked with cargo: {0} of {1}",
    L"Wagons stuck with cargo: {0} of {1}",
    L"Targets empty: {0} of {1} goods ({2}% of day)",
    L"Bus seats filled: {0}%",
    L"Mechanisms out: {0} of {1}",
    L"Output: {0}/day",
    L"Output: {0}/day",
    L"Staff: {0} of {1}",
    L"Fuel: {0} t stored, {1} t/day burned",
    L"Trash: {0} t/day new, {1} t/day cleared",
    L"Holds {0} of {1} t",
    L"Full: all {0}%, any {1}% of day",
    L"Served: {0} of {1} slots, {2} waiting",
    L"Empty: {0}",
    L"Daily: {0} boarded, {1} gave up",
    L"Crops: {0}/{1} t stored, {2} t in fields",
    L"Crop growth: {0}%",
    L"Inputs {0}/{1} d",
    L"Workers {0}/{1} d",
    L"Power {0}/{1} d",
    L"Store full {0}/{1} d",
    L"Idle {0}/{1} d",
    L"Fuel {0} d",
    L"No fuel",
    L"{0}% full",
    L"Fill {0}%, full {1}%",
    L"{0} t",
    L"{0} m\x00B3",
    L"{0} MWh",
    L"{0} GJ",
    L"Republic trash (est.): {0} t/day new, {1} t/day cleared",
    L"{0} of {1} stands overflow",
    L"{0} still collecting data",
    L"Republic trash: waiting for first full day of data",
    L"Town",
    L"CRIT",
    L"WARN",
    L"Gen (t/d)",
    L"Out (t/d)",
    L"Full %",
    L"Consumer",
    L"Low flow %",
    L"Quality %",
    L"Flow (m3/d)",
    L"Need (m3/d)",
    L"Destination",
    L"Goods / trips",
    L"Avg (t)",
    L"Fill %",
    L"Cycle (d)",
    L"Full / part",
    L"Daily waste generated and collected. The bar shows storage in use; an overflowing stand can still have space for other waste.",
    L"Low flow is the share of readings when the tank could not supply the recipe. Quality averages wet readings only.",
    L"Daily customers served and waiting. The bar marks time out of stock for the worst affected item.",
    L"Daily boardings and passengers who left without boarding.",
    L"Time away from base; average fill when loaded; vehicles stuck with cargo; time with empty targets.",
    L"Time trains are away; average fill when loaded; wagons stuck with cargo; time with empty targets.",
    L"Average daily output, utilization and the main limit or remaining days of fuel.",
    L"Empty targets",
    L"Check stock at pickup sources.",
    L"Sources had stock. Check delivery capacity.",
    L"New / collected",
    L"Flow / demand",
    L"Low flow / quality",
    L"Productivity",
    L"Factory totals count days recorded since load.",
    L"Factory productivity floor %",
    L"Factory shortage %",
    L"Fuel runway (days)",
    L"Trash full %",
    L"DO empty targets %",
    L"Shop empty %",
    L"Station gave up %",
    L"Language",
    L"Click row to jump camera",
    L"Hide construction sites",
    L"Save to stats.ini",
    L"Reset defaults",
    L"Saved. Settings applied.",
    L"Defaults applied. Save to keep.",
    L"Save to apply changes.",
    L"Save failed. Check stats.ini.",
    L"Waiting",
    L"Served / d",
    L"Gave up %",
    L"Bus fill %",
    L"Missing workers %",
    L"Muted",
    L"Mute",
    L"{0} critical, {1} warnings, {2} muted",
    L"{0} muted",
    L"Mute alerts for this building",
    L"Unmute alerts for this building",
};

static char* Trim(char* text)
{
    while (*text == ' ' || *text == '\t') ++text;
    char* end = text + strlen(text);
    while (end > text && (end[-1] == ' ' || end[-1] == '\t')) --end;
    *end = 0;
    return text;
}

static int FindKey(const char* key)
{
    for (int i = 0; i < STATS_TEXT_COUNT; ++i)
        if (strcmp(key, kKeys[i]) == 0) return i;
    return -1;
}

static int FindLanguage(const char* code)
{
    if (!code) return -1;
    if (!_stricmp(code, "zh") || !_stricmp(code, "zh-cn")) code = "zh_cn";
    if (!_stricmp(code, "zh-tw")) code = "zh_tw";
    if (!_stricmp(code, "pt") || !_stricmp(code, "pt-br")) code = "pt_br";
    for (int i = 0; i < _countof(kLanguages); ++i)
        if (!_stricmp(kLanguages[i].code, code)) return i;
    return -1;
}

static int DetectLanguage(void)
{
    if (!g_getString || !g_exeBase || !g_host || !g_host->readablePtr) return kEnglishLanguage;
    __try
    {
        if (g_host->readablePtr(g_exeBase + STATS_LANGUAGE_OBJECT_RVA, sizeof(void*)))
        {
            const wchar_t* probe = g_getString(g_exeBase + STATS_LANGUAGE_OBJECT_RVA, 301);
            if (probe && g_host->readablePtr(probe, sizeof(wchar_t)))
                for (int i = 1; i < _countof(kLanguages); ++i)
                    if (wcscmp(probe, kLanguages[i].probe) == 0) return i;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return kEnglishLanguage;
}

// Translations may reorder the six arguments, not add, omit or duplicate them.
static bool CountArguments(const wchar_t* text, int counts[6])
{
    for (; *text; ++text)
    {
        if (*text == L'}' || *text < L' ') return false;
        if (*text != L'{') continue;
        if (text[1] < L'0' || text[1] > L'5' || text[2] != L'}') return false;
        ++counts[text[1] - L'0'];
        text += 2;
    }
    return true;
}

static bool DecodeValue(const char* value, wchar_t* out, const wchar_t* english)
{
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value, -1,
                                    out, STATS_TEXT_CAPACITY);
    int actual[6] = {}, expected[6] = {};
    return count > 1 && CountArguments(out, actual) && CountArguments(english, expected) &&
           memcmp(actual, expected, sizeof(expected)) == 0;
}

static int ParseTable(Translation& table, char* bytes, DWORD size, const char* code, bool legacy)
{
    // Standalone files need no header; the legacy file always needs one.
    bool active = !legacy;
    bool seen[STATS_TEXT_COUNT] = {};
    int loaded = 0;
    char* end = bytes + size;
    *end = 0;
    for (char* line = bytes; line < end;)
    {
        char* next = (char*)memchr(line, '\n', end - line);
        if (!next) next = end;
        char* start = line;
        line = next < end ? next + 1 : end;
        if (memchr(start, 0, next - start)) continue;
        if (next > start && next[-1] == '\r') --next;
        *next = 0;
        char* text = Trim(start);
        if (*text == '[')
        {
            char* close = strchr(text, ']');
            active = close && !close[1];
            if (active) { *close = 0; active = !_stricmp(text + 1, code); }
            continue;
        }
        if (!active || !*text || *text == ';' || *text == '#') continue;
        char* equals = strchr(text, '=');
        if (!equals) continue;
        *equals = 0;
        int id = FindKey(Trim(text));
        if (id < 0) continue;
        wchar_t* out = table.text[id];
        if (seen[id])
        {
            if (*out) --loaded; // ambiguous key: use English
            *out = 0;
            continue;
        }
        seen[id] = true;
        if (DecodeValue(Trim(equals + 1), out, kEnglish[id])) ++loaded;
        else *out = 0; // MultiByteToWideChar may have written a partial result
    }
    return loaded;
}

static HANDLE OpenTable(const char* code)
{
    if (!g_host || ((!g_host->pluginDir || !*g_host->pluginDir) && (!g_host->baseDir || !*g_host->baseDir)))
    { SetLastError(ERROR_INVALID_PARAMETER); return INVALID_HANDLE_VALUE; }
    char base[MAX_PATH], module[MAX_PATH];
    const char* dirs[] = {
        g_host->pluginDir,
        g_host->baseDir && *g_host->baseDir &&
            _snprintf_s(base, MAX_PATH, _TRUNCATE, "%s\\plugins", g_host->baseDir) >= 0 ? base : NULL,
        StatsModuleDirectory(module) ? module : NULL
    };
    DWORD error = ERROR_INVALID_PARAMETER;
    for (int i = 0; i < _countof(dirs); ++i)
    {
        const char* dir = dirs[i];
        if (!dir || !*dir) continue;
        bool duplicate = false;
        for (int j = 0; j < i; ++j)
            if (dirs[j] && !_stricmp(dir, dirs[j])) duplicate = true;
        if (duplicate) continue;
        char path[MAX_PATH];
        int n = code ? _snprintf_s(path, MAX_PATH, _TRUNCATE, "%s\\lang\\%s.ini", dir, code)
                     : _snprintf_s(path, MAX_PATH, _TRUNCATE, "%s\\stats_strings.ini", dir);
        if (n < 0) { error = ERROR_FILENAME_EXCED_RANGE; continue; }
        HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (file != INVALID_HANDLE_VALUE) return file;
        error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) break;
    }
    SetLastError(error);
    return INVALID_HANDLE_VALUE;
}

static int ReadTable(HANDLE file, const char* code, bool legacy)
{
    LARGE_INTEGER size;
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > STATS_TABLE_CAPACITY)
        return 0;
    DWORD n = size.LowPart, read = 0;
    char* bytes = (char*)malloc(n + 1);
    if (!bytes) return 0;
    int loaded = 0;
    if (ReadFile(file, bytes, n, &read, NULL) && read == n &&
        !(n >= 3 && memcmp(bytes, "\xEF\xBB\xBF", 3) == 0))
    {
        g_table = (Translation*)calloc(1, sizeof(Translation));
        if (g_table)
        {
            g_table->readers = 1; // publisher, plus any reader pins
            loaded = ParseTable(*g_table, bytes, n, code, legacy);
        }
    }
    free(bytes);
    return loaded;
}

// Called once per selection, under the exclusive lock. Only a *missing* en/ru
// file consults the legacy sections. A broken or partial file uses kEnglish.
static void LoadTable(int language)
{
    const char* code = kLanguages[language].code;
    HANDLE file = OpenTable(code);
    DWORD error = file == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    bool legacy = (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) &&
                  (!strcmp(code, "en") || !strcmp(code, "ru"));
    if (legacy) file = OpenTable(NULL);
    int loaded = 0;
    ReleaseTable(g_table);
    g_table = NULL;
    if (file != INVALID_HANDLE_VALUE)
    {
        loaded = ReadTable(file, code, legacy);
        CloseHandle(file);
    }
    if (g_host && g_host->log)
        g_host->log("stats localization language=%s source=%s loaded=%d fallback_en=%d",
                    code, !loaded ? "compiled" : (legacy ? "stats_strings.ini" : "lang"),
                    loaded, STATS_TEXT_COUNT - loaded);
}

void StatsLocalizationInit(const TsmHost* host, unsigned char* exeBase,
                           StatsGetString getString)
{
    g_host = host;
    g_exeBase = exeBase;
    g_getString = getString;
    char setting[16] = "auto";
    if (host && host->configString)
        host->configString("plugins\\stats.ini", "localization", "language", setting, sizeof(setting), "auto");
    int language = FindLanguage(Trim(setting));
    if (language < 0) language = kEnglishLanguage;
    // Plugin initialization may precede the game's C3D_LANGUAGE initialization.
    AcquireSRWLockExclusive(&g_languageLock);
    InterlockedExchange(&g_resolvedLanguage, language);
    if (language) LoadTable(language);
    else { ReleaseTable(g_table); g_table = NULL; }
    ReleaseSRWLockExclusive(&g_languageLock);
}

bool StatsSetLanguageOverride(const char* code)
{
    int language = FindLanguage(code);
    if (language < 0) return false;
    if (!language) language = DetectLanguage();
    AcquireSRWLockExclusive(&g_languageLock);
    InterlockedExchange(&g_resolvedLanguage, language);
    LoadTable(language);
    ReleaseSRWLockExclusive(&g_languageLock);
    return true;
}

static void ResolveLanguage(void)
{
    if (InterlockedCompareExchange(&g_resolvedLanguage, 0, 0)) return;
    LONG resolved = DetectLanguage();
    AcquireSRWLockExclusive(&g_languageLock);
    // Never overwrite an explicit selection made while the game was queried.
    if (InterlockedCompareExchange(&g_resolvedLanguage, resolved, 0) == 0) LoadTable(resolved);
    ReleaseSRWLockExclusive(&g_languageLock);
}

const char* StatsLanguageCode(void)
{
    ResolveLanguage();
    return kLanguages[InterlockedCompareExchange(&g_resolvedLanguage, 0, 0)].code;
}

const wchar_t* StatsGameText(int id)
{
    if (id <= 0 || !g_getString || !g_exeBase || !g_host) return NULL;
    __try
    {
        const wchar_t* text = g_getString(g_exeBase + STATS_LANGUAGE_OBJECT_RVA, id);
        return (ULONG_PTR)text >= 65536 && *text ? text : NULL; // the read itself is guarded above
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return NULL; }
}

static const wchar_t* Lookup(StatsTextId id, TranslationReader& reader)
{
    if (id < 0 || id >= STATS_TEXT_COUNT) return L"";
    ResolveLanguage();
    AcquireSRWLockShared(&g_languageLock);
    Translation* current = g_table;
    if (reader.table != current)
    {
        ReleaseTable(reader.table);
        reader.table = current;
        if (current) InterlockedIncrement(&current->readers);
    }
    ReleaseSRWLockShared(&g_languageLock);
    if (current && current->text[id][0]) return current->text[id];
    return kEnglish[id];
}

const wchar_t* StatsText(StatsTextId id)
{
    return Lookup(id, g_reader);
}

void StatsFormat(wchar_t* out, size_t capacity, StatsTextId id, const wchar_t* a0,
                 const wchar_t* a1, const wchar_t* a2, const wchar_t* a3,
                 const wchar_t* a4, const wchar_t* a5)
{
    if (!out || !capacity) return;
    const wchar_t* const arguments[] = { a0, a1, a2, a3, a4, a5 };
    size_t used = 0;
    // Arguments can themselves come from StatsText. Pin the format separately
    // so an intervening reload cannot invalidate them during substitution.
    TranslationReader format = {};
    for (const wchar_t* at = Lookup(id, format); *at && used + 1 < capacity;)
    {
        if (at[0] == L'{' && at[1] >= L'0' && at[1] <= L'5' && at[2] == L'}')
        {
            for (const wchar_t* value = arguments[at[1] - L'0'];
                 value && *value && used + 1 < capacity; ++value) out[used++] = *value;
            at += 3;
        }
        else out[used++] = *at++;
    }
    out[used] = 0;
}
