#ifndef TEST_HISTORY_H
#define TEST_HISTORY_H

#include "checked.h"
#include "lib/check.h"
#include "vsr.h"

#include <stdlib.h>

/* The reports of one cluster. A report links every number in [origin, number]
 * through survived, even if some of those numbers have not been seen yet. */
struct history_report {
    uint32_t number;
    uint32_t origin;
    uint64_t survived;
};

struct history_lineage {
    struct history_report *reports;
    size_t count;
};

static inline bool history_report_add(struct history_lineage *lineage,
                                      struct history_report report)
{
    CHECK(report.number == 0 ? report.origin == 0 && report.survived == 0
                             : report.origin < report.number);
    for (size_t i = 0; i < lineage->count; i++) {
        const struct history_report *known = &lineage->reports[i];
        if (known->number == report.number) {
            CHECK(known->survived == report.survived);
            CHECK(known->origin == report.origin);
            return false;
        }
    }
    size_t count, bytes;
    CHECK(vsr_size_add(lineage->count, 1, &count));
    CHECK(vsr_size_mul(count, sizeof(report), &bytes));
    struct history_report *reports = realloc(lineage->reports, bytes);
    CHECK(reports != NULL);
    lineage->reports = reports;
    lineage->reports[lineage->count++] = report;
    return true;
}

/* Longest prefix guaranteed common by the observed reports. Try each
 * reported boundary; overlapping intervals can join prefixes transitively. */
static inline uint64_t history_prefix(const struct history_lineage *lineage,
                                      uint32_t a, uint32_t b)
{
    if (a == b)
        return UINT64_MAX;
    uint64_t shared = 0;
    for (size_t i = 0; i < lineage->count; i++) {
        uint64_t through = lineage->reports[i].survived;
        if (through <= shared)
            continue;
        uint32_t lo = a, hi = a;
        bool grew;
        do {
            grew = false;
            for (size_t j = 0; j < lineage->count; j++) {
                const struct history_report *r = &lineage->reports[j];
                if (r->survived < through || r->origin > hi || r->number < lo)
                    continue;
                if (r->origin < lo) {
                    lo = r->origin;
                    grew = true;
                }
                if (r->number > hi) {
                    hi = r->number;
                    grew = true;
                }
            }
        } while (grew && (b < lo || b > hi));
        if (lo <= b && b <= hi)
            shared = through;
    }
    return shared;
}

#endif
