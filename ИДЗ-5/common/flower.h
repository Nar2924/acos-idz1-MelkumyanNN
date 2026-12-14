#ifndef FLOWER_H
#define FLOWER_H

#include <stdbool.h>

typedef enum {
    FLOWER_AUTO = -1,
    FLOWER_WATERED,
    FLOWER_NORMAL,
    FLOWER_WILTING,
    FLOWER_DRIED,
    FLOWER_DEAD_OVERWATER
} FlowerState;

typedef struct {
    FlowerState state;
    double moisture;
    double dry_rate;
    // Начальная точка текущего участка высыхания или полива.
    double since;
    double start_moisture;
    int watering_by; // -1 если никто не поливает
    double remaining_water;
    double watering_rate;
    double protected_until;
    int water_count;
    bool dead;
} Flower;

#endif
