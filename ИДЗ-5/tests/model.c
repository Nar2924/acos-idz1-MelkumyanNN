#include "../garden/garden_logic.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static void record(void *context, GardenEvent event, int flower, int previous) {
    (void)previous;
    assert(flower == 0);
    if (event == WATERING_FINISHED)
        ++*(int *)context;
}

int main(void) {
    int completed = 0;
    Config cfg = config_defaults();
    cfg.flower_count = 1;
    cfg.initial_moisture = 35;
    cfg.dry_rate_min = cfg.dry_rate_max = 0;
    cfg.water_volume = 1;
    cfg.protection_interval = 0.2;
    Garden *g = garden_create(&cfg);
    assert(g);
    Flower *f = &g->flowers[0];

    assert(garden_try_watering(g, 0, 0, 1, 10) == WATER_STARTED);
    assert(garden_try_watering(g, 0, 0, 2, 10) == WATER_RETRY);
    assert(f->watering_by == 1);
    for (int step = 1; step <= 10; ++step) {
        garden_tick(g, step / 100.0, record, &completed);
        assert(completed == (step == 10));
    }
    assert(f->moisture == 36 && f->water_count == 1 && f->watering_by == -1);
    assert(garden_try_watering(g, 0, 0, 2, 10) == WATER_RETRY);
    garden_tick(g, 0.29, record, &completed);
    assert(!garden_is_available(g, f));
    garden_tick(g, 0.30, record, &completed);
    assert(garden_is_available(g, f));
    assert(garden_try_watering(g, 0, 1, 2, 10) == WATER_STARTED);
    garden_tick(g, 0.35, record, &completed);
    garden_cancel_watering(g, f);
    garden_tick(g, 0.40, record, &completed);
    assert(f->moisture == 36.5 && f->water_count == 1);
    free(g);

    cfg.initial_state = FLOWER_WATERED;
    cfg.initial_moisture = 41;
    cfg.dry_rate_min = cfg.dry_rate_max = 10;
    g = garden_create(&cfg);
    assert(g);
    f = &g->flowers[0];
    garden_tick(g, 0.10, record, &completed);
    assert(f->state == FLOWER_WILTING && !garden_is_available(g, f));
    garden_tick(g, 0.20, record, &completed);
    assert(garden_is_available(g, f));
    garden_tick(g, 2.60, record, &completed);
    assert(f->state == FLOWER_DRIED && g->alive_count == 0);
    assert(garden_try_watering(g, 0, 0, 1, 20) == WATER_RETRY);
    free(g);
    puts("OK: watering=0.100 protection_end=0.300, cancellation, thresholds, dead flower");
}
