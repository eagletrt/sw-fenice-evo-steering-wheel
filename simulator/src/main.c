/*!
 * \file main.c
 * \date 2026-10-21
 * \authors Alessandro Bridi [ale.bridi15@gmail.com]
 *
 * \brief Host-side simulator for the steering-wheel firmware.
 *
 * \details Runs the real hardware-agnostic firmware (Core/Src/steering) on the
 *     PC: the same scheduler, task table, FSM, CAN router and screen as the
 *     wheel. Only the hardware hooks of SchedulerConfig are replaced: the
 *     millisecond tick, the input sampling (keyboard), the LTDC/DMA2D
 *     framebuffers (a Tigr window), CAN send (printed) and the UART logger
 *     (stdout). CAN frames can be injected from the keyboard and go through
 *     the router exactly like frames received by FDCAN.
 *
 *     Keyboard map:
 *       q/w  manettino FRONT_LEFT   (POWER)            -/+
 *       a/s  manettino FRONT_RIGHT  (REGEN)            -/+
 *       z/x  manettino FRONT_CENTER (TORQUE VECTORING) -/+
 *       e    button BOTTOM_LEFT  (TELEMETRY LOG toggle)
 *       d    button BOTTOM_RIGHT (LAUNCH CONTROL toggle)
 *       r/f  buttons TOP_LEFT / TOP_RIGHT: driver actions REPEAT / OK (hold),
 *            BACK / SELECT in the menu; both together, held 1 s: menu combo
 *       z/x  center manettino, also the menu cursor
 *       c/v  paddles TOP_LEFT / TOP_RIGHT (PTT, hold)
 *       b/n  paddles BOTTOM_LEFT / BOTTOM_RIGHT (DEBUG: previous / next tab)
 *       t    TS-on button (hold)
 *       1    next kraken status of the simulated ECU (EcuFsm every 200 ms)
 *       5    next mission of the simulated ECU (anything but MANUAL shows the AS page)
 *       2    inject one step of telemetry (SoC, temperatures, laps)
 *       p    toggle a continuous telemetry feed
 *       3    toggle flashing traffic of another board (FLASH page, wheel muted)
 *       4    next board for the flashing traffic
 *
 *     Options:
 *       --screenshot <file.ppm>  run for SIMULATOR_SCREENSHOT_DELAY_MS (past the boot logo), save the
 *                                whole window (dashboard + status strip) as a
 *                                binary PPM and exit.
 *       --replay <from> <to>     for each step from \p from to \p to: one frame
 *                                with telemetry step s, then one frame with
 *                                only the ECU status changed (to s mod the
 *                                number of kraken statuses), SIMULATOR_REPLAY_PERIOD_MS
 *                                apart. Consecutive frames change different
 *                                boxes, so with --screenshot replaying 0..N must
 *                                give the same image as N..N: any box missing
 *                                from a back buffer shows up.
 *       --debug <tab>            go to DEBUG after the boot logo and show
 *                                tab \p tab (0 = HV ... 12 = WHEEL), e.g.
 *                                with --screenshot.
 *       --flash <id>             start with flashing traffic on, from the
 *                                board whose FlashingTx ID is \p id (e.g. 0x66
 *                                for the pedals).
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "arena-allocator-api.h"
#include "can/bus/can-communications-api.h"
#include "can/router/can-communications-router-api.h"
#include "can-primary-api.h"
#include "can-primary.h"
#include "can-version.h"
#include "ui/screen/screen-api.h"
#include "eagletrt-api.h"
#include "inputs/raw/inputs-api.h"
#include "util/logger/logger-api.h"
#include "pal-api.h"
#include "app/scheduler/scheduler-api.h"
#include "app/fsm/wheel-fsm-api.h"
#include "ui/data/ui-data-api.h"

#include "tigr.h"

#define SIMULATOR_DASHBOARD_WIDTH (STYLE_SCREEN_WIDTH)
#define SIMULATOR_DASHBOARD_HEIGHT (STYLE_SCREEN_HEIGHT)
#define SIMULATOR_STATUS_HEIGHT (44)
#define SIMULATOR_WIDTH (SIMULATOR_DASHBOARD_WIDTH)
#define SIMULATOR_HEIGHT (SIMULATOR_DASHBOARD_HEIGHT + SIMULATOR_STATUS_HEIGHT)

#define SIMULATOR_FRAME_PERIOD_MS (16U)   /*!< Window refresh, ~60 Hz like the LTDC scanout */
#define SIMULATOR_IDLE_SLEEP_NS (500000L) /*!< Sleep between scheduler routines, keeps the 1 ms tasks on time */
#define SIMULATOR_FEED_PERIOD_MS (200U)   /*!< Continuous telemetry feed period */
#define SIMULATOR_FLASH_PERIOD_MS (50U)   /*!< Flashing traffic period, well inside FLASH_MONITOR_TIMEOUT_MS */
#define SIMULATOR_NS_PER_US (1000U)       /*!< "Cycles" are nanoseconds on the PC */
#define SIMULATOR_CAN_ID_COUNT (2048U)    /*!< Standard 11-bit identifiers */
#define SIMULATOR_LOGGER_RX_CAPACITY (1U) /*!< Same sizes as the wheel's logger */
#define SIMULATOR_LOGGER_TX_CAPACITY (10U)
#define SIMULATOR_LOGGER_MAX_MSG_SIZE (64U)
#define SIMULATOR_SCREENSHOT_DELAY_MS (1500U)
#define SIMULATOR_REPLAY_PERIOD_MS (30U)                                                   /*!< Longer than the render period: one step per frame */
#define SIMULATOR_MASK_SIZE (128U * 1024U) /*!< Same scratch size as the wheel (ltdc.c) */ /*!< Boot + first telemetry rendered well before this */

/*!
 * \brief Keyboard key held for each physical button (0 = not mapped).
 */
EAGLETRT_STATIC const int simulator_button_keys[INPUTS_SHARED_BUTTON_ID_COUNT] = {
    [INPUTS_SHARED_BUTTON_ID_TS_ON] = 'T',
    [INPUTS_SHARED_BUTTON_ID_TOP_LEFT] = 'R',
    [INPUTS_SHARED_BUTTON_ID_BOTTOM_LEFT] = 'E',
    [INPUTS_SHARED_BUTTON_ID_TOP_RIGHT] = 'F',
    [INPUTS_SHARED_BUTTON_ID_BOTTOM_RIGHT] = 'D',
    [INPUTS_SHARED_BUTTON_ID_PADDLE_TOP_LEFT] = 'C',
    [INPUTS_SHARED_BUTTON_ID_PADDLE_BOTTOM_LEFT] = 'B',
    [INPUTS_SHARED_BUTTON_ID_PADDLE_TOP_RIGHT] = 'V',
    [INPUTS_SHARED_BUTTON_ID_PADDLE_BOTTOM_RIGHT] = 'N',
};

/*!
 * \brief Keys turning each manettino one step down / up.
 */
EAGLETRT_STATIC const int simulator_knob_keys[INPUTS_SHARED_KNOB_ID_COUNT][2] = {
    [INPUTS_SHARED_KNOB_ID_FRONT_LEFT] = { 'Q', 'W' },
    [INPUTS_SHARED_KNOB_ID_FRONT_RIGHT] = { 'A', 'S' },
    [INPUTS_SHARED_KNOB_ID_FRONT_CENTER] = { 'Z', 'X' },
};

/*! \brief Number of kraken statuses the simulated ECU cycles through. */
#define SIMULATOR_KRAKEN_STATUS_COUNT ((uint8_t)CAN_PRIMARY_KRAKEN_STATUS_AS_EMERGENCY_WAIT_TS_DISCHARGE + 1U)
/*! \brief Number of missions the simulated ECU cycles through. */
#define SIMULATOR_MISSION_COUNT ((uint8_t)CAN_PRIMARY_AS_MISSIONS_INSPECTION + 1U)

/*!
 * \brief Last frame sent on each identifier, to print only what changes.
 */
struct SimulatorSentFrame {
    bool seen;
    uint8_t length;
    uint8_t data[CAN_COMMUNICATIONS_FRAME_DATA_SIZE];
};

EAGLETRT_STATIC Tigr *window;

/* Double-buffered framebuffers, same convention as Core/Src/ltdc.c: the
 * window shows display_framebuffer while the raster draws into
 * draw_framebuffer; a swap flips them (no copy, see simulator_swap_framebuffers). */
EAGLETRT_STATIC TPixel simulator_framebuffer_a[SIMULATOR_DASHBOARD_WIDTH * SIMULATOR_DASHBOARD_HEIGHT];
EAGLETRT_STATIC TPixel simulator_framebuffer_b[SIMULATOR_DASHBOARD_WIDTH * SIMULATOR_DASHBOARD_HEIGHT];
EAGLETRT_STATIC TPixel *simulator_display_framebuffer = simulator_framebuffer_a;
EAGLETRT_STATIC TPixel *simulator_draw_framebuffer = simulator_framebuffer_b;

/* Mask scratch (AXI SRAM on the wheel). */
EAGLETRT_STATIC uint8_t simulator_mask[SIMULATOR_MASK_SIZE];

/* Input state written by the window loop, read by the scheduler inputs task. */
EAGLETRT_STATIC bool simulator_button_held[INPUTS_SHARED_BUTTON_ID_COUNT];
EAGLETRT_STATIC bool simulator_button_tapped[INPUTS_SHARED_BUTTON_ID_COUNT];
EAGLETRT_STATIC int16_t simulator_knob_positions[INPUTS_SHARED_KNOB_ID_COUNT];

EAGLETRT_STATIC struct SimulatorSentFrame simulator_sent_frames[CAN_COMMUNICATION_NETWORK_COUNT][SIMULATOR_CAN_ID_COUNT];
EAGLETRT_STATIC uint8_t simulator_ecu_status = CAN_PRIMARY_KRAKEN_STATUS_IDLE;
EAGLETRT_STATIC uint8_t simulator_mission = CAN_PRIMARY_AS_MISSIONS_MANUAL;
/*! \brief Control maps the simulated ECU applies: it takes the wheel's ControlMapsSet and reports them back. */
EAGLETRT_STATIC struct CanPrimaryControlmaps simulator_ecu_maps = { .power = 0.5F, .torque_vectoring = 0.4F, .regen = 0.3F, .slip = false };
EAGLETRT_STATIC uint32_t simulator_feed_step;
EAGLETRT_STATIC bool simulator_feed_enabled;
EAGLETRT_STATIC bool simulator_flash_enabled;
EAGLETRT_STATIC int simulator_debug_tab = -1; /*!< --debug: tab to open, -1 for none */
EAGLETRT_STATIC uint32_t simulator_flash_id = CAN_PRIMARY_MESSAGE_FRAME_ID_PEDALSFLASHINGTX;

EAGLETRT_STATIC struct ArenaAllocatorHandler simulator_arena;
EAGLETRT_STATIC struct PalHandler simulator_logger_pal;

/*!
 * \brief Monotonic nanoseconds since an arbitrary origin.
 */
EAGLETRT_STATIC uint64_t simulator_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((uint64_t)ts.tv_sec * 1000000000ULL) + (uint64_t)ts.tv_nsec;
}

EAGLETRT_STATIC uint64_t simulator_start_ns;

/*!
 * \brief Millisecond tick since the simulator started (HAL_GetTick on the wheel).
 *
 * \details CLOCK_MONOTONIC keeps ticking while the process sleeps, which is
 *     what the popup and the tasks expect (clock() is CPU time).
 */
EAGLETRT_STATIC uint32_t simulator_get_tick(void) {
    return (uint32_t)((simulator_now_ns() - simulator_start_ns) / 1000000ULL);
}

/*!
 * \brief Free-running "cycle counter" for the task statistics: nanoseconds.
 */
EAGLETRT_STATIC uint32_t simulator_get_cycles(void) {
    return (uint32_t)simulator_now_ns();
}

/*!
 * \brief Raster rectangle callback, stand-in for ltdc_draw_rectangle + DMA2D.
 *
 * \details Alpha-blends \p color over the draw framebuffer, like the DMA2D
 *     blend used for the anti-aliased fonts.
 */
EAGLETRT_STATIC enum RasterReturnCode simulator_draw_rectangle(uint16_t x, uint16_t y, uint16_t w, uint16_t h, struct Color color) {
    if (x >= SIMULATOR_DASHBOARD_WIDTH || y >= SIMULATOR_DASHBOARD_HEIGHT) {
        return RASTER_RC_OK;
    }
    const uint16_t x_end = ((uint32_t)x + w > SIMULATOR_DASHBOARD_WIDTH) ? SIMULATOR_DASHBOARD_WIDTH : (uint16_t)(x + w);
    const uint16_t y_end = ((uint32_t)y + h > SIMULATOR_DASHBOARD_HEIGHT) ? SIMULATOR_DASHBOARD_HEIGHT : (uint16_t)(y + h);
    for (uint16_t row = y; row < y_end; row++) {
        for (uint16_t col = x; col < x_end; col++) {
            TPixel *dst = &simulator_draw_framebuffer[(row * SIMULATOR_DASHBOARD_WIDTH) + col];
            const uint8_t a = color.a;
            dst->r = (uint8_t)(((color.r * a) + (dst->r * (255U - a))) / 255U);
            dst->g = (uint8_t)(((color.g * a) + (dst->g * (255U - a))) / 255U);
            dst->b = (uint8_t)(((color.b * a) + (dst->b * (255U - a))) / 255U);
            dst->a = 255;
        }
    }
    return RASTER_RC_OK;
}

/*!
 * \brief Mask callback, stand-in for ltdc_draw_mask + the DMA2D A8 blend.
 *
 * \details Pixel alpha = coverage * color alpha / 255, blended over the draw
 *     framebuffer; clipped to the dashboard like the wheel.
 */
EAGLETRT_STATIC enum RasterReturnCode simulator_draw_mask(uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint8_t *mask, struct Color color) {
    for (uint32_t row = 0U; row < h; row++) {
        const uint32_t screen_y = (uint32_t)y + row;
        if (screen_y >= SIMULATOR_DASHBOARD_HEIGHT) {
            break;
        }
        for (uint32_t col = 0U; col < w; col++) {
            const uint32_t screen_x = (uint32_t)x + col;
            if (screen_x >= SIMULATOR_DASHBOARD_WIDTH) {
                break;
            }
            const uint32_t a = ((uint32_t)mask[(row * w) + col] * color.a) / 255U;
            if (a == 0U) {
                continue;
            }
            TPixel *dst = &simulator_draw_framebuffer[(screen_y * SIMULATOR_DASHBOARD_WIDTH) + screen_x];
            dst->r = (uint8_t)(((color.r * a) + (dst->r * (255U - a))) / 255U);
            dst->g = (uint8_t)(((color.g * a) + (dst->g * (255U - a))) / 255U);
            dst->b = (uint8_t)(((color.b * a) + (dst->b * (255U - a))) / 255U);
            dst->a = 255;
        }
    }
    return RASTER_RC_OK;
}

/*!
 * \brief Mirror of ltdc_swap_framebuffers: flip, no copy.
 *
 * \details Like the wheel, the new draw buffer is one frame behind and the
 *     screen module redraws into it what it drew last time: any mistake in
 *     that bookkeeping shows up here as stale boxes flickering between frames.
 */
EAGLETRT_STATIC void simulator_swap_framebuffers(void) {
    TPixel *tmp = simulator_display_framebuffer;
    simulator_display_framebuffer = simulator_draw_framebuffer;
    simulator_draw_framebuffer = tmp;
}

/*!
 * \brief Scheduler inputs task hook: report the keyboard as buttons and manettini.
 *
 * \details Same observation model as i2c_inputs_poll/gpio_inputs_poll: every
 *     poll reports the current level of each button and the accumulated
 *     position of each manettino, the inputs module does edge detection. A
 *     tap shorter than one poll is reported as pressed for one poll.
 */
EAGLETRT_STATIC void simulator_poll_inputs(uint32_t tick_ms) {
    EAGLETRT_API_UNUSED(tick_ms);
    for (uint8_t id = 0U; id < INPUTS_SHARED_BUTTON_ID_COUNT; id++) {
        if (simulator_button_keys[id] == 0) {
            continue;
        }
        const bool pressed = simulator_button_held[id] || simulator_button_tapped[id];
        simulator_button_tapped[id] = false;
        EAGLETRT_API_UNUSED(inputs_api_update_button((enum InputsSharedButtonID)id, pressed));
    }
    for (uint8_t id = 0U; id < INPUTS_SHARED_KNOB_ID_COUNT; id++) {
        EAGLETRT_API_UNUSED(inputs_api_update_knob((enum InputsSharedKnobID)id, simulator_knob_positions[id]));
    }
}

/*!
 * \brief Reset request from the CAN router (bootloader IDs). Nothing to reset on the PC.
 */
EAGLETRT_STATIC void simulator_reset(void) {
    static bool reported = false;
    if (!reported) {
        reported = true;
        printf("[SIM] reset into the bootloader requested over CAN (ignored)\n");
    }
}

/*!
 * \brief Hardware part of the WHEEL debug page: an idle bus, a power-on reset.
 */
EAGLETRT_STATIC void simulator_read_health(struct WheelHealth *health) {
    health->can_tx_fifo_free = 32U;
    health->can_tx_fifo_size = 32U;
    health->reset_cause = WHEEL_HEALTH_RESET_POR;
}

/*!
 * \brief Print a frame the firmware sends, only when its content changes.
 */
EAGLETRT_STATIC enum CanCommunicationReturnCode simulator_can_send(enum CanCommunicationNetwork network, const struct CanCommunicationFrame *frame) {
    if (network == CAN_COMMUNICATION_NETWORK_PRIMARY && frame->id == CAN_PRIMARY_MESSAGE_FRAME_ID_CONTROLMAPSSET) {
        // The simulated ECU applies the wheel's maps (reported back with EcuFsm).
        union CanPrimaryMessage set;
        uint8_t data[CAN_COMMUNICATIONS_FRAME_DATA_SIZE];
        memcpy(data, frame->data, sizeof(data));
        if (can_primary_api_deserialize_from_id(CAN_PRIMARY_MESSAGE_FRAME_ID_CONTROLMAPSSET, data, &set) >= 0) {
            simulator_ecu_maps = (struct CanPrimaryControlmaps){ .power = set.controlmapsset.power, .torque_vectoring = set.controlmapsset.torque_vectoring, .regen = set.controlmapsset.regen, .slip = set.controlmapsset.slip };
        }
    }
    if (frame->id >= SIMULATOR_CAN_ID_COUNT) {
        return CAN_COMMUNICATION_RC_OK;
    }
    struct SimulatorSentFrame *last = &simulator_sent_frames[network][frame->id];
    if (last->seen && last->length == frame->length && memcmp(last->data, frame->data, frame->length) == 0) {
        return CAN_COMMUNICATION_RC_OK;
    }
    last->seen = true;
    last->length = frame->length;
    memcpy(last->data, frame->data, frame->length);

    printf("[CAN TX] %s 0x%03X [%u]", (network == CAN_COMMUNICATION_NETWORK_PRIMARY) ? "primary  " : "secondary", (unsigned)frame->id, (unsigned)frame->length);
    for (uint8_t i = 0U; i < frame->length; i++) {
        printf(" %02X", frame->data[i]);
    }
    printf("\n");
    return CAN_COMMUNICATION_RC_OK;
}

EAGLETRT_STATIC enum CanCommunicationReturnCode simulator_can_send_primary(const struct CanCommunicationFrame *frame) {
    return simulator_can_send(CAN_COMMUNICATION_NETWORK_PRIMARY, frame);
}

EAGLETRT_STATIC enum CanCommunicationReturnCode simulator_can_send_secondary(const struct CanCommunicationFrame *frame) {
    return simulator_can_send(CAN_COMMUNICATION_NETWORK_SECONDARY, frame);
}

/*!
 * \brief UART logger stand-in: print the formatted record.
 */
EAGLETRT_STATIC enum PalReturnCode simulator_logger_transmit(const struct PalMessage *message) {
    if (message == NULL) {
        return PAL_RC_NULL_POINTER;
    }
    fwrite(message->payload, 1U, strnlen((const char *)message->payload, message->size), stdout);
    return PAL_RC_OK;
}

/*!
 * \brief Queue a primary frame as if FDCAN had received it, through the same acceptance filter.
 */
EAGLETRT_STATIC void simulator_receive(const struct CanCommunicationFrame *frame) {
    if (!can_communications_router_api_accepts(CAN_COMMUNICATION_NETWORK_PRIMARY, frame->id)) {
        printf("[SIM] 0x%03X rejected by the FDCAN filter\n", (unsigned)frame->id);
        return;
    }
    if (can_communications_api_add_to_rx_buffer(CAN_COMMUNICATION_NETWORK_PRIMARY, frame) != CAN_COMMUNICATION_RC_OK) {
        printf("[SIM] RX queue full, 0x%03X dropped\n", (unsigned)frame->id);
    }
}

/*!
 * \brief Serialize a libcan message and receive it.
 */
EAGLETRT_STATIC void simulator_inject(enum CanPrimaryMessageFrameId id, union CanPrimaryMessage *message, uint8_t length) {
    struct CanCommunicationFrame frame = { .id = (uint32_t)id, .length = length };
    if (can_primary_api_serialize_from_id(id, message, frame.data) == -1) {
        printf("[SIM] cannot serialize 0x%03X\n", (unsigned)id);
        return;
    }
    simulator_receive(&frame);
}

/*!
 * \brief Inject EcuFsm with the current simulated vehicle status.
 */
EAGLETRT_STATIC void simulator_inject_ecu_status(void) {
    union CanPrimaryMessage message = { 0 };
    message.ecufsm.kraken_status = (enum CanPrimaryKrakenStatus)simulator_ecu_status;
    message.ecufsm.mission = (enum CanPrimaryAsMissions)simulator_mission;
    message.ecufsm.as_status = (simulator_mission == CAN_PRIMARY_AS_MISSIONS_MANUAL) ? CAN_PRIMARY_AS_STATUS_AS_OFF : CAN_PRIMARY_AS_STATUS_AS_READY;
    simulator_inject(CAN_PRIMARY_MESSAGE_FRAME_ID_ECUFSM, &message, can_primary_byte_size_ecufsm);
    message.controlmaps = simulator_ecu_maps;
    simulator_inject(CAN_PRIMARY_MESSAGE_FRAME_ID_CONTROLMAPS, &message, can_primary_byte_size_controlmaps);
}

EAGLETRT_STATIC void simulator_inject_debug(uint32_t step);

/*!
 * \brief Inject one step of every telemetry message the dashboard renders.
 *
 * \details Values sweep with \p step so every field visibly changes and the
 *     warning/error colours show up over a full sweep.
 */
EAGLETRT_STATIC void simulator_inject_telemetry(uint32_t step) {
    union CanPrimaryMessage message;
    const float sweep = (float)(step % 50U) / 50.0F; /* 0..1 */

    memset(&message, 0, sizeof(message));
    message.tsacmainboardestimatedsoc.soc = 1.0F - sweep;
    simulator_inject(CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDESTIMATEDSOC, &message, can_primary_byte_size_tsacmainboardestimatedsoc);

    memset(&message, 0, sizeof(message));
    message.tsacmainboardtemperatureinfo.max = 25.0F + (sweep * 40.0F);
    simulator_inject(CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDTEMPERATUREINFO, &message, can_primary_byte_size_tsacmainboardtemperatureinfo);

    memset(&message, 0, sizeof(message));
    message.invertertemperature.temperature_fl = 30.0F + (sweep * 50.0F);
    message.invertertemperature.temperature_fr = 28.0F + (sweep * 50.0F);
    message.invertertemperature.temperature_rl = 26.0F + (sweep * 50.0F);
    message.invertertemperature.temperature_rr = 24.0F + (sweep * 50.0F);
    simulator_inject(CAN_PRIMARY_MESSAGE_FRAME_ID_INVERTERTEMPERATURE, &message, can_primary_byte_size_invertertemperature);

    memset(&message, 0, sizeof(message));
    message.motortemperature.temperature_fl = 40.0F + (sweep * 80.0F);
    message.motortemperature.temperature_fr = 42.0F + (sweep * 80.0F);
    message.motortemperature.temperature_rl = 44.0F + (sweep * 80.0F);
    message.motortemperature.temperature_rr = 46.0F + (sweep * 80.0F);
    simulator_inject(CAN_PRIMARY_MESSAGE_FRAME_ID_MOTORTEMPERATURE, &message, can_primary_byte_size_motortemperature);

    /* 10 microsectors, one per step; a lap every 10 steps, lasting 80 s + the delta. */
    memset(&message, 0, sizeof(message));
    static const enum CanPrimarySectorStatus sector_status[] = { CAN_PRIMARY_SECTOR_STATUS_FAST, CAN_PRIMARY_SECTOR_STATUS_SLOW, CAN_PRIMARY_SECTOR_STATUS_BEST, CAN_PRIMARY_SECTOR_STATUS_FAST };
    message.sectorinfo = (struct CanPrimarySectorinfo){
        .count = 10U,
        .index = (uint8_t)(1U + (step % 10U)),
        .lap = (uint8_t)(1U + ((step / 10U) % 22U)),
        .status = sector_status[step % 4U],
        .time = 80.0F + (sweep * 4.0F),
        .delta_best_lap = (sweep * 4.0F) - 2.0F,
    };
    simulator_inject(CAN_PRIMARY_MESSAGE_FRAME_ID_SECTORINFO, &message, can_primary_byte_size_sectorinfo);

    memset(&message, 0, sizeof(message));
    message.lvacestimatedsoc.soc = 0.9F - (sweep * 0.3F);
    simulator_inject(CAN_PRIMARY_MESSAGE_FRAME_ID_LVACESTIMATEDSOC, &message, can_primary_byte_size_lvacestimatedsoc);

    memset(&message, 0, sizeof(message));
    message.estimatedvehiclevelocity.u = sweep * 33.0F;
    simulator_inject(CAN_PRIMARY_MESSAGE_FRAME_ID_ESTIMATEDVEHICLEVELOCITY, &message, can_primary_byte_size_estimatedvehiclevelocity);

    /* First half of the sweep on the throttle, second half on the brake. */
    memset(&message, 0, sizeof(message));
    message.pedalsthrottle.travel = (sweep < 0.5F) ? sweep * 2.0F : 0.0F;
    simulator_inject(CAN_PRIMARY_MESSAGE_FRAME_ID_PEDALSTHROTTLE, &message, can_primary_byte_size_pedalsthrottle);

    memset(&message, 0, sizeof(message));
    const float bar = (sweep < 0.5F) ? 0.0F : (sweep - 0.5F) * 200.0F;
    message.pedalsbrake.pressure_fl = bar;
    message.pedalsbrake.pressure_fr = bar;
    message.pedalsbrake.pressure_rl = bar * 0.6F;
    message.pedalsbrake.pressure_rr = bar * 0.6F;
    message.pedalsbrake.bots_voltage = 24.0F;
    simulator_inject(CAN_PRIMARY_MESSAGE_FRAME_ID_PEDALSBRAKE, &message, can_primary_byte_size_pedalsbrake);

    /* The shutdown opens at the end of every sweep. */
    memset(&message, 0, sizeof(message));
    message.tsacmainboardfeedbackshutdown.sd_end = ((step % 50U) < 45U) ? 24.0F : 0.0F;
    simulator_inject(CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDFEEDBACKSHUTDOWN, &message, can_primary_byte_size_tsacmainboardfeedbackshutdown);

    simulator_inject_debug(step);
}

/*! \brief Serialize and receive one message whose union member was filled. */
#define SIMULATOR_SEND(member, name) simulator_inject(CAN_PRIMARY_MESSAGE_FRAME_ID_##name, &message, can_primary_byte_size_##member)

/*!
 * \brief Inject one step of every message the debug tabs show.
 */
EAGLETRT_STATIC void simulator_inject_debug(uint32_t step) {
    union CanPrimaryMessage message;
    const float sweep = (float)(step % 50U) / 50.0F; /* 0..1 */

    memset(&message, 0, sizeof(message));
    message.tsacmainboardvoltageinfo = (struct CanPrimaryTsacmainboardvoltageinfo){ .ts = 505.0F + (sweep * 5.0F), .total = 512.0F, .min = 4.05F, .max = 4.12F };
    SIMULATOR_SEND(tsacmainboardvoltageinfo, TSACMAINBOARDVOLTAGEINFO);
    message.tsacmainboardcurrentinfo = (struct CanPrimaryTsacmainboardcurrentinfo){ .current = 12.4F + (sweep * 100.0F), .power = 6.3F + (sweep * 50.0F) };
    SIMULATOR_SEND(tsacmainboardcurrentinfo, TSACMAINBOARDCURRENTINFO);
    memset(&message, 0, sizeof(message));
    message.tsacmainboardtemperatureinfo = (struct CanPrimaryTsacmainboardtemperatureinfo){ .min = 31.0F, .max = 38.0F + (sweep * 10.0F) };
    SIMULATOR_SEND(tsacmainboardtemperatureinfo, TSACMAINBOARDTEMPERATUREINFO);
    memset(&message, 0, sizeof(message));
    message.tsacmainboardfeedback.plausible_state = true;
    message.tsacmainboardfeedback.tsal_green = 5.0F;
    message.tsacmainboardfeedback.airn_close_com = true;
    message.tsacmainboardfeedback.airp_close_com = true;
    message.tsacmainboardfeedback.airn_open_mec = 20.0F;
    message.tsacmainboardfeedback.airp_open_mec = 20.0F;
    message.tsacmainboardfeedback.ams_fault_cockpit_led = true;
    message.tsacmainboardfeedback.imd_fault_cockpit_led = true;
    SIMULATOR_SEND(tsacmainboardfeedback, TSACMAINBOARDFEEDBACK);
    memset(&message, 0, sizeof(message));
    message.tsacstatus.mainboard_status = CAN_PRIMARY_TSAC_MAINBOARD_STATUS_TS_ON;
    SIMULATOR_SEND(tsacstatus, TSACSTATUS);
    memset(&message, 0, sizeof(message));
    message.tsacmainboardshutdown = (struct CanPrimaryTsacmainboardshutdown){ .interlock_tsac_voltage = 24.0F, .ams_voltage = 24.0F, .imd_voltage = 24.0F };
    SIMULATOR_SEND(tsacmainboardshutdown, TSACMAINBOARDSHUTDOWN);
    message.tsacmainboardcoolingtemperature1 = (struct CanPrimaryTsacmainboardcoolingtemperature1){ .inlet = 31.0F, .outlet1 = 33.0F, .outlet2 = 35.0F, .outlet3 = 38.0F };
    SIMULATOR_SEND(tsacmainboardcoolingtemperature1, TSACMAINBOARDCOOLINGTEMPERATURE1);
    message.tsacmainboardcoolingtemperature2 = (struct CanPrimaryTsacmainboardcoolingtemperature2){ .outlet4 = 34.0F, .outlet5 = 32.0F, .outlet6 = 36.0F };
    SIMULATOR_SEND(tsacmainboardcoolingtemperature2, TSACMAINBOARDCOOLINGTEMPERATURE2);

    message.ecutorquerequested = (struct CanPrimaryEcutorquerequested){ .torque_fl = 21.0F * sweep, .torque_fr = 21.0F * sweep, .torque_rl = 24.0F * sweep, .torque_rr = 23.0F * sweep };
    SIMULATOR_SEND(ecutorquerequested, ECUTORQUEREQUESTED);
    message.motortorquereadings = (struct CanPrimaryMotortorquereadings){ .torque_fl = 20.0F * sweep, .torque_fr = 20.5F * sweep, .torque_rl = 23.0F * sweep, .torque_rr = 22.0F * sweep };
    SIMULATOR_SEND(motortorquereadings, MOTORTORQUEREADINGS);
    memset(&message, 0, sizeof(message));
    message.motorspeed = (struct CanPrimaryMotorspeed){ .speed_fl = (int16_t)(9000.0F * sweep), .speed_fr = (int16_t)(9100.0F * sweep), .speed_rl = (int16_t)(9500.0F * sweep), .speed_rr = (int16_t)(9400.0F * sweep) };
    SIMULATOR_SEND(motorspeed, MOTORSPEED);
    memset(&message, 0, sizeof(message));
    message.invertertelemetry = (struct CanPrimaryInvertertelemetry){ .dc_link = 509.0F, .control_enable = true, .inverter1_status = CAN_PRIMARY_INVERTER_STATUS_DRIVE, .inverter2_status = CAN_PRIMARY_INVERTER_STATUS_DRIVE, .inverter3_status = CAN_PRIMARY_INVERTER_STATUS_CONFIG_ERROR, .inverter4_status = CAN_PRIMARY_INVERTER_STATUS_IDLE };
    SIMULATOR_SEND(invertertelemetry, INVERTERTELEMETRY);
    memset(&message, 0, sizeof(message));
    message.brakebias = (struct CanPrimaryBrakebias){ .measured = 0.55F + (0.1F * sweep), .target = 0.58F };
    SIMULATOR_SEND(brakebias, BRAKEBIAS);
    memset(&message, 0, sizeof(message));
    message.pedalsthrottlevoltages = (struct CanPrimaryPedalsthrottlevoltages){ .apps1 = 0.5F + (4.0F * sweep), .apps2 = 0.6F + (3.8F * sweep), .apps3 = 0.7F + (3.6F * sweep), .pressure_fl = 0.5F + (4.0F * sweep), .pressure_fr = 0.5F + (4.0F * sweep), .pressure_rl = 0.5F + (2.4F * sweep), .pressure_rr = 0.5F + (2.4F * sweep) };
    SIMULATOR_SEND(pedalsthrottlevoltages, PEDALSTHROTTLEVOLTAGES);
    memset(&message, 0, sizeof(message));
    message.coolingmotortemperature = (struct CanPrimaryCoolingmotortemperature){ .front_left = 44.0F, .front_right = 45.0F, .rear_left = 47.0F, .rear_right = 46.0F };
    SIMULATOR_SEND(coolingmotortemperature, COOLINGMOTORTEMPERATURE);
    message.coolingcircuittemperature = (struct CanPrimaryCoolingcircuittemperature){ .radiator_left = 41.0F, .radiator_right = 40.0F };
    SIMULATOR_SEND(coolingcircuittemperature, COOLINGCIRCUITTEMPERATURE);
    message.coolingout = (struct CanPrimaryCoolingout){ .pump_left = 0.8F, .pump_right = 0.78F, .fan_left = 0.45F, .fan_right = 0.45F };
    SIMULATOR_SEND(coolingout, COOLINGOUT);

    /* BSPD opens at the end of every sweep: the first open node is the cause. */
    const float sdc = ((step % 50U) < 45U) ? 24.0F : 0.0F;
    message.dasshutdown = (struct CanPrimaryDasshutdown){ .mushroom_right = 24.0F, .mushroom_left = 24.0F, .mushroom_cockpit = 24.0F, .inertia = 24.0F };
    SIMULATOR_SEND(dasshutdown, DASSHUTDOWN);
    message.shutdownecu = (struct CanPrimaryShutdownecu){ .voltage_in = 24.0F, .voltage_out = 24.0F };
    SIMULATOR_SEND(shutdownecu, SHUTDOWNECU);
    message.piposhutdown = (struct CanPrimaryPiposhutdown){ .lvms = 24.0F, .hvd = 24.0F, .bspd = sdc, .asms = 0.0F, .res = 24.0F, .tsms = 24.0F };
    SIMULATOR_SEND(piposhutdown, PIPOSHUTDOWN);
    message.brakesebs = (struct CanPrimaryBrakesebs){ .pressure_tank1 = 6.1F, .pressure_tank2 = 6.0F, .pressure_line1 = 6.2F, .pressure_line2 = 6.1F, .load_line1 = 312U, .load_line2 = 298U, .shutdown_voltage = 24.0F };
    SIMULATOR_SEND(brakesebs, BRAKESEBS);

    memset(&message, 0, sizeof(message));
    message.lvacvoltageinfo = (struct CanPrimaryLvacvoltageinfo){ .total = 25.1F, .min = 4.15F, .max = 4.19F, .current = 5.7F };
    SIMULATOR_SEND(lvacvoltageinfo, LVACVOLTAGEINFO);
    memset(&message, 0, sizeof(message));
    message.lvactemperatureinfo = (struct CanPrimaryLvactemperatureinfo){ .max = 34.0F };
    SIMULATOR_SEND(lvactemperatureinfo, LVACTEMPERATUREINFO);
    message.lvacfsm.status = CAN_PRIMARY_LVAC_STATUS_IDLE;
    SIMULATOR_SEND(lvacfsm, LVACFSM);
    message.pipofsm.status = CAN_PRIMARY_PIPO_STATUS_IDLE;
    SIMULATOR_SEND(pipofsm, PIPOFSM);
    message.steeringfsm.status = CAN_PRIMARY_STEERING_STATUS_IDLE;
    SIMULATOR_SEND(steeringfsm, STEERINGFSM);
    message.pedalsfsm.status = CAN_PRIMARY_PEDALS_STATUS_IDLE;
    SIMULATOR_SEND(pedalsfsm, PEDALSFSM);
    message.dasfrontfsm.status = CAN_PRIMARY_DAS_FRONT_STATUS_IDLE;
    SIMULATOR_SEND(dasfrontfsm, DASFRONTFSM);
    message.dasrearfsm.status = CAN_PRIMARY_DAS_REAR_STATUS_FLASH;
    SIMULATOR_SEND(dasrearfsm, DASREARFSM);
    message.telemetryfsm.status = CAN_PRIMARY_TELEMETRY_STATUS_RUN;
    SIMULATOR_SEND(telemetryfsm, TELEMETRYFSM);
    memset(&message, 0, sizeof(message));
    message.pipopowersupply = (struct CanPrimaryPipopowersupply){ .voltage_in_lvac = 24.1F, .voltage_in_corvi = 23.8F, .voltage_out_hp = 24.0F, .voltage_out_lp = 24.0F, .current = 21.4F, .power = 142.0F };
    SIMULATOR_SEND(pipopowersupply, PIPOPOWERSUPPLY);
    memset(&message, 0, sizeof(message));
    message.pipofuses = (struct CanPrimaryPipofuses){ .fuse_tlm = true, .fuse_powertrain = true, .fuse_lights = false, .fuse_driver = true, .fuse_shutdown = true, .fuse_cooling_right = true, .fuse_cooling_left = true, .fuse_vision = true, .fuse_pc_as = true, .fuse_steering = true, .fuse_ebs = true };
    SIMULATOR_SEND(pipofuses, PIPOFUSES);
    memset(&message, 0, sizeof(message));
    message.linecurrentlowpower = (struct CanPrimaryLinecurrentlowpower){ .tlm = 0.3F, .powertrain = 3.4F, .lights = 0.2F, .driver = 0.9F, .shutdown = 0.6F };
    SIMULATOR_SEND(linecurrentlowpower, LINECURRENTLOWPOWER);
    message.linecurrenthighpower = (struct CanPrimaryLinecurrenthighpower){ .cooling_right = 5.0F, .cooling_left = 5.1F };
    SIMULATOR_SEND(linecurrenthighpower, LINECURRENTHIGHPOWER);
    message.linecurrenthighpoweras = (struct CanPrimaryLinecurrenthighpoweras){ .vision = 1.2F, .pc_as = 2.2F, .steering = 0.4F, .ebs = 0.2F };
    SIMULATOR_SEND(linecurrenthighpoweras, LINECURRENTHIGHPOWERAS);

    memset(&message, 0, sizeof(message));
    message.imuacceleration = (struct CanPrimaryImuacceleration){ .x = 0.62F, .y = 1.21F * sweep, .z = 0.98F, .temperature = 39.0F };
    SIMULATOR_SEND(imuacceleration, IMUACCELERATION);
    memset(&message, 0, sizeof(message));
    message.imuangularrate = (struct CanPrimaryImuangularrate){ .x = 2.1F, .y = 0.4F, .z = 34.8F * sweep };
    SIMULATOR_SEND(imuangularrate, IMUANGULARRATE);
    memset(&message, 0, sizeof(message));
    message.estimatedvehicleposition.psi = sweep * 2.5F;
    SIMULATOR_SEND(estimatedvehicleposition, ESTIMATEDVEHICLEPOSITION);

    /* Board versions: PIPO on an older libcan shows the mismatch. */
    message.eculibcanversion = (struct CanPrimaryEculibcanversion){ .major = (uint16_t)can_version_major, .minor = (uint16_t)can_version_minor, .patch = (uint16_t)can_version_patch };
    SIMULATOR_SEND(eculibcanversion, ECULIBCANVERSION);
    message.ecuversioninfo = (struct CanPrimaryEcuversioninfo){ .commit_hash = 0xa1b2c3dU };
    SIMULATOR_SEND(ecuversioninfo, ECUVERSIONINFO);
    message.pipolibcanversion = (struct CanPrimaryPipolibcanversion){ .major = 17U };
    SIMULATOR_SEND(pipolibcanversion, PIPOLIBCANVERSION);
    message.pipoversioninfo = (struct CanPrimaryPipoversioninfo){ .commit_hash = 0x3d2e9aaU };
    SIMULATOR_SEND(pipoversioninfo, PIPOVERSIONINFO);
    message.pedalslibcanversion = (struct CanPrimaryPedalslibcanversion){ .major = (uint16_t)can_version_major, .minor = (uint16_t)can_version_minor, .patch = (uint16_t)can_version_patch };
    SIMULATOR_SEND(pedalslibcanversion, PEDALSLIBCANVERSION);
    message.telemetryversioninfo = (struct CanPrimaryTelemetryversioninfo){ .commit_hash = 0x5e11af7U };
    SIMULATOR_SEND(telemetryversioninfo, TELEMETRYVERSIONINFO);
}

/*!
 * \brief Queue one frame of another board's flashing traffic (content is irrelevant).
 */
EAGLETRT_STATIC void simulator_inject_flashing(void) {
    const struct CanCommunicationFrame frame = { .id = simulator_flash_id, .length = 8U };
    simulator_receive(&frame);
}

/*!
 * \brief Next board's FlashingTx ID, skipping the wheel's own (that one means "reset").
 */
EAGLETRT_STATIC void simulator_next_flash_board(void) {
    simulator_flash_id += 2U;
    if (simulator_flash_id == CAN_PRIMARY_MESSAGE_FRAME_ID_STEERINGWHEELFLASHINGTX) {
        simulator_flash_id += 2U;
    }
    if (simulator_flash_id > CAN_PRIMARY_MESSAGE_FRAME_ID_STEERINGBOARDFLASHINGTX) {
        simulator_flash_id = CAN_PRIMARY_MESSAGE_FRAME_ID_ECUFLASHINGTX;
    }
}

/*!
 * \brief Read one window frame of keyboard input into the simulated inputs and CAN injections.
 */
EAGLETRT_STATIC void simulator_handle_keyboard(void) {
    for (uint8_t id = 0U; id < INPUTS_SHARED_BUTTON_ID_COUNT; id++) {
        const int key = simulator_button_keys[id];
        if (key == 0) {
            continue;
        }
        simulator_button_held[id] = tigrKeyHeld(window, key) != 0;
        if (tigrKeyDown(window, key) != 0) {
            simulator_button_tapped[id] = true;
        }
    }
    for (uint8_t id = 0U; id < INPUTS_SHARED_KNOB_ID_COUNT; id++) {
        if (tigrKeyDown(window, simulator_knob_keys[id][0]) != 0) {
            simulator_knob_positions[id]--;
        }
        if (tigrKeyDown(window, simulator_knob_keys[id][1]) != 0) {
            simulator_knob_positions[id]++;
        }
    }

    if (tigrKeyDown(window, '1') != 0) {
        simulator_ecu_status = (uint8_t)((simulator_ecu_status + 1U) % SIMULATOR_KRAKEN_STATUS_COUNT);
        simulator_inject_ecu_status();
    }
    if (tigrKeyDown(window, '5') != 0) {
        simulator_mission = (uint8_t)((simulator_mission + 1U) % SIMULATOR_MISSION_COUNT);
        simulator_inject_ecu_status();
    }
    if (tigrKeyDown(window, '2') != 0) {
        simulator_inject_telemetry(simulator_feed_step++);
    }
    if (tigrKeyDown(window, 'P') != 0) {
        simulator_feed_enabled = !simulator_feed_enabled;
    }
    if (tigrKeyDown(window, '3') != 0) {
        simulator_flash_enabled = !simulator_flash_enabled;
    }
    if (tigrKeyDown(window, '4') != 0) {
        simulator_next_flash_board();
    }
}

/*!
 * \brief Copy the displayed framebuffer to the window (the LTDC scanout).
 */
EAGLETRT_STATIC void simulator_blit_display_framebuffer(void) {
    for (int y = 0; y < SIMULATOR_DASHBOARD_HEIGHT; y++) {
        memcpy(&window->pix[y * window->w],
               &simulator_display_framebuffer[y * SIMULATOR_DASHBOARD_WIDTH],
               (size_t)SIMULATOR_DASHBOARD_WIDTH * sizeof(TPixel));
    }
}

/*!
 * \brief Status strip under the dashboard: key help and simulated state.
 */
EAGLETRT_STATIC void simulator_draw_status(void) {
    const TPixel background = tigrRGB(16, 16, 16);
    const TPixel text = tigrRGB(200, 200, 200);
    tigrFill(window, 0, SIMULATOR_DASHBOARD_HEIGHT, SIMULATOR_WIDTH, SIMULATOR_STATUS_HEIGHT, background);
    tigrPrint(window, tfont, 6, SIMULATOR_DASHBOARD_HEIGHT + 6, text, "knobs q/w a/s z/x | buttons e d r f | PTT c v | b n | TSon t | 1 ECU | 2 telemetry | p feed | 3 flash | 4 board");
    tigrPrint(window, tfont, 6, SIMULATOR_DASHBOARD_HEIGHT + 24, text, "FSM %s   ECU %s mission %u   telemetry feed %s   flashing 0x%03X %s", wheel_fsm_api_get_state_name(scheduler_api_get_fsm_state()), ui_data_api_ecu_state_name(simulator_ecu_status, NULL), (unsigned)simulator_mission, simulator_feed_enabled ? "ON" : "off", (unsigned)simulator_flash_id, simulator_flash_enabled ? "ON" : "off");
}

/*!
 * \brief Save the window content as a binary PPM (P6).
 *
 * \retval 0 on success, 1 if the file cannot be written.
 */
EAGLETRT_STATIC int simulator_save_screenshot(const char *path) {
    FILE *file = fopen(path, "wb");
    if (file == NULL) {
        fprintf(stderr, "cannot write %s\n", path);
        return 1;
    }
    fprintf(file, "P6\n%d %d\n255\n", window->w, window->h);
    for (int i = 0; i < window->w * window->h; i++) {
        const unsigned char rgb[3] = { window->pix[i].r, window->pix[i].g, window->pix[i].b };
        fwrite(rgb, 1U, sizeof(rgb), file);
    }
    fclose(file);
    printf("[SIM] screenshot saved to %s\n", path);
    return 0;
}

int main(int argc, char **argv) {
    const char *screenshot_path = NULL;
    bool replay = false;
    uint32_t replay_step = 0U;
    uint32_t replay_to = 0U;
    bool replay_ecu_phase = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--screenshot") == 0 && (i + 1) < argc) {
            screenshot_path = argv[++i];
        } else if (strcmp(argv[i], "--replay") == 0 && (i + 2) < argc) {
            replay = true;
            replay_step = (uint32_t)strtoul(argv[++i], NULL, 10);
            replay_to = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--debug") == 0 && (i + 1) < argc) {
            simulator_debug_tab = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--flash") == 0 && (i + 1) < argc) {
            simulator_flash_enabled = true;
            simulator_flash_id = (uint32_t)strtoul(argv[++i], NULL, 0);
        }
    }

    /* Line-buffered even when piped to a file, so logs survive a kill. */
    setvbuf(stdout, NULL, _IOLBF, 0);
    simulator_start_ns = simulator_now_ns();

    arena_allocator_api_init(&simulator_arena);
    EAGLETRT_API_UNUSED(pal_api_init(&simulator_logger_pal,
                                     SIMULATOR_LOGGER_RX_CAPACITY,
                                     SIMULATOR_LOGGER_TX_CAPACITY,
                                     SIMULATOR_LOGGER_MAX_MSG_SIZE,
                                     NULL,
                                     simulator_logger_transmit,
                                     NULL,
                                     NULL,
                                     &simulator_arena));
    EAGLETRT_API_UNUSED(logger_api_init(&simulator_logger_pal, true));

    window = tigrWindow(SIMULATOR_WIDTH, SIMULATOR_HEIGHT, "Fenice Evo steering wheel simulator", 0);
    if (window == NULL) {
        fprintf(stderr, "cannot open the simulator window\n");
        return 1;
    }

    const struct SchedulerConfig config = {
        .post = {
            .can_network_configs = {
                [CAN_COMMUNICATION_NETWORK_PRIMARY] = {
                    .cs_enter = NULL,
                    .cs_exit = NULL,
                    .on_receive = can_communications_router_api_receive_primary,
                    .send = simulator_can_send_primary,
                },
                [CAN_COMMUNICATION_NETWORK_SECONDARY] = {
                    .cs_enter = NULL,
                    .cs_exit = NULL,
                    .on_receive = can_communications_router_api_receive_secondary,
                    .send = simulator_can_send_secondary,
                },
            },
            .draw_rectangle = simulator_draw_rectangle,
            .screen_accelerators = {
                .draw_mask = simulator_draw_mask,
                .mask_buffer = simulator_mask,
                .mask_size = SIMULATOR_MASK_SIZE,
            },
        },
        .get_tick = simulator_get_tick,
        .poll_inputs = simulator_poll_inputs,
        .swap_framebuffers = simulator_swap_framebuffers,
        .reset = simulator_reset,
        .read_health = simulator_read_health,
        .get_cycles = simulator_get_cycles,
        .cycles_per_us = SIMULATOR_NS_PER_US,
    };
    if (scheduler_api_init(&config) != SCHEDULER_RC_OK) {
        fprintf(stderr, "scheduler init failed\n");
        tigrFree(window);
        return 1;
    }
    if (scheduler_api_get_fsm_state() == WHEEL_FSM_STATE_ERROR) {
        fprintf(stderr, "POST failed, the FSM is in ERROR\n");
    }

    /* Start from a populated dashboard instead of dashes. */
    simulator_inject_ecu_status();
    simulator_inject_telemetry(simulator_feed_step++);

    uint32_t last_frame_ms = 0U;
    uint32_t last_feed_ms = 0U;
    uint32_t last_ecu_ms = 0U;
    uint32_t last_flash_ms = 0U;
    uint32_t last_replay_ms = simulator_get_tick();
    while (tigrClosed(window) == 0) {
        // --debug: IDLE -> MENU -> DEBUG once the boot logo is over, then the tab.
        if (simulator_debug_tab >= 0) {
            const enum WheelFsmState state = scheduler_api_get_fsm_state();
            if (state == WHEEL_FSM_STATE_IDLE) {
                EAGLETRT_API_UNUSED(wheel_fsm_api_request(WHEEL_FSM_STATE_MENU));
            } else if (state == WHEEL_FSM_STATE_MENU) {
                EAGLETRT_API_UNUSED(wheel_fsm_api_request(WHEEL_FSM_STATE_DEBUG));
            } else if (state == WHEEL_FSM_STATE_DEBUG) {
                EAGLETRT_API_UNUSED(screen_api_debug_step((int8_t)simulator_debug_tab));
                simulator_debug_tab = -1;
            }
        }
        if (scheduler_api_routine() != SCHEDULER_RC_OK) {
            fprintf(stderr, "scheduler routine failed\n");
        }

        const uint32_t now = simulator_get_tick();
        if (replay && replay_step <= replay_to && (now - last_replay_ms) >= SIMULATOR_REPLAY_PERIOD_MS) {
            last_replay_ms = now;
            if (!replay_ecu_phase) {
                simulator_feed_step = replay_step; /* resent below until the next step */
                simulator_inject_telemetry(replay_step);
            } else {
                simulator_ecu_status = (uint8_t)(replay_step % SIMULATOR_KRAKEN_STATUS_COUNT);
                simulator_inject_ecu_status();
                replay_step++;
            }
            replay_ecu_phase = !replay_ecu_phase;
        }
        // A live ECU repeats EcuFsm: the wheel treats silence as an unknown state.
        if ((now - last_ecu_ms) >= (uint32_t)can_primary_cycle_time_ecufsm) {
            last_ecu_ms = now;
            simulator_inject_ecu_status();
        }
        // Telemetry is resent even without the feed: the wheel shows "--" for silent messages.
        if ((now - last_feed_ms) >= SIMULATOR_FEED_PERIOD_MS) {
            last_feed_ms = now;
            simulator_inject_telemetry(simulator_feed_enabled ? simulator_feed_step++ : simulator_feed_step);
        }

        if (simulator_flash_enabled && (now - last_flash_ms) >= SIMULATOR_FLASH_PERIOD_MS) {
            last_flash_ms = now;
            simulator_inject_flashing();
        }

        if ((now - last_frame_ms) >= SIMULATOR_FRAME_PERIOD_MS) {
            last_frame_ms = now;
            simulator_blit_display_framebuffer();
            simulator_draw_status();
            tigrUpdate(window);
            simulator_handle_keyboard();
            if (screenshot_path != NULL && now >= SIMULATOR_SCREENSHOT_DELAY_MS) {
                const int rc = simulator_save_screenshot(screenshot_path);
                tigrFree(window);
                return rc;
            }
        } else {
            const struct timespec pause = { .tv_sec = 0, .tv_nsec = SIMULATOR_IDLE_SLEEP_NS };
            nanosleep(&pause, NULL);
        }
    }

    tigrFree(window);
    return 0;
}
