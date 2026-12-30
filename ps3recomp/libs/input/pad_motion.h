/* Motion sensors for the SIXAXIS block of CellPadData.
 *
 * Every reading is first put into SDL's axes: +X to the player's right, +Y up
 * through the buttons, +Z towards the player; a pad lying flat reads +1 g on
 * Y. The PS3 pad counts the other way round 512, 113 a g, and its one gyro is
 * the turn around Y, 123 for 90 degrees a second. At rest: 512 399 512 512. */
#ifndef PAD_MOTION_H
#define PAD_MOTION_H

static short pad_motion_word(float v)
{
    v += v < 0.0f ? -0.5f : 0.5f;
    const int w = 512 + (int)v;
    return (short)(w < 0 ? 0 : w > 1023 ? 1023 : w);
}

/* ax ay az in g, yaw in degrees a second. */
static void pad_motion_ps3(float ax, float ay, float az, float yaw, short out[4])
{
    out[0] = pad_motion_word(ax * -113.0f);
    out[1] = pad_motion_word(ay * -113.0f);
    out[2] = pad_motion_word(az * -113.0f);
    out[3] = pad_motion_word(yaw * (-123.0f / 90.0f));
}

static short pad_motion_s16(const unsigned char* p) { return (short)(p[0] | (p[1] << 8)); }

/* DualShock 4 / DualSense: d = the first gyro byte (pitch, yaw, roll, then the
 * three accelerometer axes). 8192 a g, 16.4 a degree/s before calibration.
 * 0 = the pad has no sensors (some copies send zeros). */
static int pad_motion_sony(const unsigned char* d, short out[4])
{
    const short ax = pad_motion_s16(d + 6), ay = pad_motion_s16(d + 8), az = pad_motion_s16(d + 10);
    if (!ax && !ay && !az) return 0;
    pad_motion_ps3(ax / 8192.0f, ay / 8192.0f, az / 8192.0f, pad_motion_s16(d + 2) / 16.4f, out);
    return 1;
}

/* Switch Pro, report 0x30: d = the first accelerometer byte. 4096 a g, 16.4 a
 * degree/s; its axes are turned (X towards the TV, Y left, Z up). */
static int pad_motion_switch(const unsigned char* d, short out[4])
{
    const short x = pad_motion_s16(d), y = pad_motion_s16(d + 2), z = pad_motion_s16(d + 4);
    if (!x && !y && !z) return 0;
    pad_motion_ps3(-y / 4096.0f, z / 4096.0f, -x / 4096.0f, pad_motion_s16(d + 10) / 16.4f, out);
    return 1;
}
#endif
