/* Native main of jobmod_3b72..: CAR, the physics step of one vehicle: body, wheels, springs, engine,
 * gearbox and differentials, cut into a fixed number of small steps.
 *
 * Table: +0 parameters (0 up to +30 a matrix, +40 time step, +44 steps, +48 surfaces a row), +8 the car,
 *        +10 surface table {grip, depth, -}.
 * Car: +0 wheels (every 2C0), +B00 springs (every 180), +1100 engine, +1190 gearbox, +11F8 differentials
 *      (every 78), +13D0 inputs, +1430 numbers for each wheel, +1450 forces, +1480 wheels, differentials,
 *      +14A0 body, +1620 speeds, +16E0 what the game reads back, +1EB0 a work area.
 * The parts name each other by address and by vtable: the drive train is a tree of wheels (C0B8),
 * the gearbox (C0E8) and differentials (C118). */
#ifndef SPU_NJ_CAR_H
#define SPU_NJ_CAR_H
#include "spu_njob.h"
#include "spu_nj_fx.h"
#include "spu_nj_hide.h"
#include "spu_nj_bones.h"
#ifdef SPU_NJOB_OK
extern spu_nat g_nat_car;
int nj_car_main(uint8_t* ls, uint32_t t);       /* spu_njob.c */
#endif
#endif
