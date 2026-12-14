#include "garden_logic.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>

// Сумма 0,1 и 0,2 может быть больше 0,3 на один разряд представления.
static bool reached(double value, double limit) {
    return value >= limit || (isfinite(limit) && limit - value <= 4 * DBL_EPSILON * fabs(limit));
}

static FlowerState calculate_flower_state(const Garden *garden, const Flower *flower);

Garden *garden_create(const Config *config) {
    Garden *garden = calloc(1, sizeof(*garden) + (size_t)config->flower_count * sizeof(Flower));
    if (!garden) {
        return NULL;
    }
    garden->config = *config;
    garden->alive_count = config->flower_count;
    for (int i = 0; i < config->flower_count; ++i) {
        Flower *flower = &garden->flowers[i];
        flower->start_moisture = flower->moisture = config->initial_moisture;
        flower->dry_rate = config->dry_rate_min + (config->dry_rate_max - config->dry_rate_min) *
                                                      ((double)rand() / RAND_MAX);
        flower->watering_by = -1;
        flower->state = config->initial_state == FLOWER_AUTO
                            ? calculate_flower_state(garden, flower)
                            : config->initial_state;
        if (flower->state == FLOWER_WATERED) {
            flower->protected_until = config->protection_interval;
        }
        if (flower->state == FLOWER_DRIED || flower->state == FLOWER_DEAD_OVERWATER) {
            flower->dead = true;
            --garden->alive_count;
        }
    }
    return garden;
}

static FlowerState calculate_flower_state(const Garden *garden, const Flower *flower) {
    if (flower->moisture <= garden->config.dry_threshold) {
        return FLOWER_DRIED;
    }
    if (flower->moisture <= garden->config.wilt_threshold) {
        return FLOWER_WILTING;
    }
    if (!reached(garden->current_time, flower->protected_until)) {
        return FLOWER_WATERED;
    }
    return FLOWER_NORMAL;
}

const char *flower_state_name(FlowerState state) {
    switch (state) {
    case FLOWER_AUTO:
        return "AUTO";
    case FLOWER_WATERED:
        return "WATERED";
    case FLOWER_NORMAL:
        return "NORMAL";
    case FLOWER_WILTING:
        return "WILTING";
    case FLOWER_DRIED:
        return "DRIED";
    case FLOWER_DEAD_OVERWATER:
        return "DEAD_OVERWATER";
    }
    return "UNKNOWN";
}

void garden_tick(Garden *garden, double target, GardenNotify notify, void *context) {
    garden->current_time = target;
    for (int i = 0; i < garden->config.flower_count; ++i) {
        Flower *flower = &garden->flowers[i];
        if (flower->dead) {
            continue;
        }

        // Считаем от начала участка, чтобы ошибка не росла с числом шагов.
        double elapsed = target - flower->since;
        if (flower->watering_by == -1) {
            double loss = flower->dry_rate * elapsed;
            flower->moisture =
                reached(loss, flower->start_moisture) ? 0.0 : flower->start_moisture - loss;
        } else {
            double volume = garden->config.water_volume;
            double added = flower->watering_rate * elapsed;
            double finish = flower->since + volume / flower->watering_rate;
            bool done = reached(target, finish) || added >= volume;
            if (done)
                added = volume;
            flower->moisture = flower->start_moisture + added;
            flower->remaining_water = volume - added;
            if (done) {
                int gardener_id = flower->watering_by;
                garden_cancel_watering(garden, flower);
                flower->protected_until = garden->current_time + garden->config.protection_interval;
                ++flower->water_count;
                notify(context, WATERING_FINISHED, i, gardener_id);
            }
        }

        FlowerState previous = flower->state;
        flower->state = calculate_flower_state(garden, flower);
        if (flower->state == FLOWER_DRIED) {
            flower->dead = true;
            --garden->alive_count;
        }
        if (previous != flower->state) {
            notify(context, FLOWER_CHANGED, i, previous);
        }
    }
}

bool garden_is_available(const Garden *garden, const Flower *flower) {
    return flower->state == FLOWER_WILTING && flower->watering_by == -1 &&
           reached(garden->current_time, flower->protected_until);
}

WateringResult garden_try_watering(Garden *garden, int flower_id, int observed_cycles,
                                   int gardener_id, double speed) {
    Flower *flower = &garden->flowers[flower_id];
    // Устаревший выбор второго садовника не считается повторным поливом.
    if (flower->dead || flower->watering_by != -1 || flower->water_count != observed_cycles) {
        return WATER_RETRY;
    }
    if (!reached(garden->current_time, flower->protected_until)) {
        flower->state = FLOWER_DEAD_OVERWATER;
        flower->dead = true;
        --garden->alive_count;
        return WATER_OVERFLOW;
    }
    if (!garden_is_available(garden, flower)) {
        return WATER_RETRY;
    }
    flower->since = garden->current_time;
    flower->start_moisture = flower->moisture;
    flower->watering_by = gardener_id;
    flower->remaining_water = garden->config.water_volume;
    flower->watering_rate = speed;
    return WATER_STARTED;
}

void garden_cancel_watering(const Garden *garden, Flower *flower) {
    flower->since = garden->current_time;
    flower->start_moisture = flower->moisture;
    flower->watering_by = -1;
    flower->remaining_water = 0.0;
    flower->watering_rate = 0.0;
}
