// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Use the real sampler and limit classifier, not a second implementation of either.
#include "stats.cpp"

namespace
{
template<class T> T& Field(void* p, size_t offset) { return *(T*)((BYTE*)p + offset); }
void Range(void* p, size_t offset, void* data, int bytes)
{
    Field<void*>(p, offset) = data;
    Field<void*>(p, offset + 8) = Field<void*>(p, offset + 16) = (BYTE*)data + bytes;
}
int CanRead(const void* p, size_t n) { return p && n; }
struct Entry { BYTE* resource; float amount, extra; };
BYTE fabric[0x380] = "fabric", clothes[0x380] = "clothes";
struct House
{
    BYTE building[0x1400], desc[0xE98], record[0xE0];
    Entry entry, output;
    void Init(int type, float quantity)
    {
        Field<BYTE*>(building, 0x318) = desc;
        Field<int>(desc, 0x368) = type;
        Field<float>(building, 0x604) = 1;
        Field<float>(record, 0x8C) = 100;
        Range(building, 0x970, record, sizeof(record));
        entry = { fabric, quantity };
        output = { fabric, 1 };
        Range(record, 0, &entry, sizeof(entry));
        Range(desc, 0x8C8, &output, sizeof(output));
    }
} tailor, mill, warehouse;
BYTE ports[3][0x60], links[3][0x200], nodes[3][2][0xA0];
void* occupants[3][2];
void Connect(int i, House* source, int side)
{
    Field<int>(ports[i], 0) = 3;
    Field<void*>(ports[i], 0x28) = links[i];
    links[i][0x141] = 1;
    Field<int>(links[i], 0x1BC) = side + 1;
    for (int s = 0; s < 2; ++s)
    {
        occupants[i][s] = s == side ? source : &tailor;
        Field<void*>(links[i], 0x20 + 8*s) = nodes[i][s];
        Range(nodes[i][s], 0x70, &occupants[i][s], 8);
    }
}

bool Sample(double expected, bool observed = true)
{
    FactorySample sample = {};
    sample.building = &tailor;
    sample.consumptionCount = 1;
    sample.consumption[0].resourcePointer = fabric;
    sample.productionCount = 1;
    sample.production[0].resourcePointer = clothes;
    ReadRecipeStocks(&sample);
    StatsRenderFactoryRef ref = {};
    ref.inputCount = 1;
    ref.inputs[0].nominalRate = 10;
    ref.inputs[0].unitKind = STATS_UNIT_MASS;
    StatsRenderDailyFrame day = {};
    day.stockInputCount = sample.stockObserved[0] ? 1 : 0;
    day.stockInputs[0].quantity = (float)sample.inputStock[0];
    const bool shortOfFabric = StatsFactoryDayLimit(&ref, &day, NULL) == FACTORY_LIMIT_INPUT_SHORT;
    return sample.stockComplete && sample.stockObserved[0] == observed && !sample.outputStockObserved[0] &&
           sample.inputStock[0] == expected && shortOfFabric == (observed && expected == 0);
}
}

int main()
{
    TsmHost host = {};
    host.readablePtr = CanRead;
    TsmBind(&host);
    Field<float>(fabric, 0xCC) = 1;
    tailor.Init(6, 0); mill.Init(6, 18); warehouse.Init(5, 4);
    Range(tailor.building, 0xA10, ports, sizeof(ports));
    Connect(0, &mill, 0); Connect(1, &mill, 1); Connect(2, &warehouse, 0);
    links[2][0x141] = 0;
    bool ok = Sample(18);
    printf("CHECK fabric_prevents_false_shortage=%d\n", (int)ok);
    Field<int>(links[0], 0x1BC) = 2;
    Field<int>(links[1], 0x1BC) = 1;
    ok &= Sample(0);
    Field<int>(links[1], 0x1BC) = 0;
    links[2][0x141] = 1;
    ok &= Sample(22);
    mill.output.resource = clothes; // another consumer's inputs are not supply
    ok &= Sample(4);
    mill.output.resource = fabric;
    mill.building[0xEA8] = 1;
    ok &= Sample(4);
    Field<float>(warehouse.building, 0x604) = 0.99f;
    ok &= Sample(0);
    tailor.entry.amount = 3;
    Field<void*>(ports[0], 0x28) = (void*)1; // SEH: the local sample still stands
    ok &= Sample(3);
    Range(tailor.building, 0xA10, ports, sizeof(ports) - 1);
    ok &= Sample(3);
    // Oil pipe with a bend in it. Nodes own both the path and neighbor
    // vectors; no building or branching junction in the middle is followed.
    BYTE oil[0x380] = "oil";
    Field<float>(oil, 0xCC + 3 * 0x20) = 1;
    warehouse.entry.resource = oil;
    Field<float>(warehouse.building, 0x604) = 1;
    Field<int>(warehouse.record, 0x90) = 3;
    Range(tailor.building, 0xA10, ports, 0x60);
    Connect(0, &warehouse, 1);
    Field<int>(ports[0], 0) = 4;
    ports[0][4] = ports[0][0x40] = 1;
    BYTE bend[0xA0] = {};
    void* segments[] = { links[0], links[1] };
    void* neighbors[] = { nodes[0][0], nodes[0][1] };
    Field<void*>(ports[0], 0x30) = neighbors[0];
    Field<void*>(links[0], 0x28) = bend;
    Range(neighbors[0], 0x28, segments, 8);
    Range(bend, 0x28, segments, 16);
    Range(bend, 0x10, neighbors, 16);
    Range(neighbors[1], 0x28, segments + 1, 8);
    ok &= ConnectedStock::Read(&tailor, oil, false).quantity == 4;
    links[1][0x141] = 0;
    ok &= !ConnectedStock::Read(&tailor, oil, false).found;
    links[1][0x141] = 1;
    Field<int>(warehouse.record, 0x90) = 2;
    ok &= !ConnectedStock::Read(&tailor, oil, false).found;
    printf("CHECK only_usable_distinct_suppliers=%d\n", (int)ok);
    // One empty connected store must not turn two ambiguous, full on-site stores into zero.
    Connect(0, &warehouse, 0);
    Field<int>(warehouse.record, 0x90) = 0;
    warehouse.entry = { fabric, 0 };
    tailor.entry.amount = 40;
    BYTE local[2][0xE0];
    Entry second = { fabric, 40 };
    for (auto& record : local) memcpy(record, tailor.record, sizeof(record));
    Range(local[1], 0, &second, sizeof(second));
    Range(&tailor, 0x970, local, sizeof(local));
    links[0][0x141] = 0;
    bool ambiguous = Sample(0, false);
    links[0][0x141] = 1;
    ambiguous &= Sample(0, false);
    Range(&tailor, 0x970, local, 0);
    ambiguous &= Sample(0); // the lone empty warehouse really is a known zero
    printf("CHECK ambiguous_stock_stays_unknown=%d\n", (int)ambiguous);
    return ok && ambiguous ? 0 : 1;
}
