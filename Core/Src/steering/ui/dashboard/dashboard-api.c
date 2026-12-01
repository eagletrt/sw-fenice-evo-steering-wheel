/*!
 * \file dashboard-api.c
 * \date 2026-06-07
 * \authors Alessandro Bridi [ale.bridi15@gmail.com]
 * \ingroup Core
 *
 * \brief Implementation of the driver dashboard layout and its sync.
 *
 * \details The layout table drives initialization: each row pins one box to
 *     a rectangle, a font size, a text offset and colours (coordinates 1:1
 *     from the Figma draft). dashboard_api_sync formats the UI data snapshot
 *     into the boxes and flags only what changed.
 */

#include "ui/dashboard/dashboard-api.h"
#include "ui/data/ui-data-api.h"
#include "vehicle/shutdown/shutdown-api.h"

#include "box-api.h"
#include "eagletrt-api.h"
#include "label-api.h"
#include "can-primary.h"
#include "raster-fonts.h"

#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/*!
 * \brief Static descriptor of one box.
 */
struct DashboardFieldLayout {
    struct BoxRectangle rect; /*!< Where the box sits on the 800x480 screen */
    uint16_t font_size;       /*!< Pixel height of the text (labelled boxes only) */
    int16_t offset_y;         /*!< Text top, from the top of the box (Figma text y) */
    uint32_t background_argb; /*!< Box fill */
    uint32_t text_argb;       /*!< Text colour (labelled boxes only) */
    const char *initial_text; /*!< Text until the first sync, NULL for a box without a label */
};

#define DASHBOARD_LABEL(x, y, w, h, size, offset, text) { { x, y, w, h }, size, offset, DASHBOARD_COLOR_CELL, DASHBOARD_COLOR_LABEL, text }
#define DASHBOARD_VALUE(x, y, w, h, size, offset) { { x, y, w, h }, size, offset, DASHBOARD_COLOR_CELL, DASHBOARD_COLOR_VALUE, DASHBOARD_NO_VALUE }
#define DASHBOARD_FILL(x, y, w, h, argb) { { x, y, w, h }, 0U, 0, argb, 0U, NULL }
#define DASHBOARD_SECTOR_X (578U) /*!< Left end of the microsector bars */
#define DASHBOARD_SECTOR_Y (81U)
#define DASHBOARD_SECTOR_SPAN (214U) /*!< Width they share */
#define DASHBOARD_SECTOR_H (8U)
#define DASHBOARD_SECTOR_GAP (2U)
#define DASHBOARD_SECTOR_HIDDEN_X (570U) /*!< A bar not in use: 1 px in the strip's colour, in its left margin */
#define DASHBOARD_SECTOR_HIDDEN DASHBOARD_FILL(DASHBOARD_SECTOR_HIDDEN_X, DASHBOARD_SECTOR_Y, 1U, DASHBOARD_SECTOR_H, DASHBOARD_COLOR_CELL)

// clang-format off
EAGLETRT_STATIC const struct DashboardFieldLayout prv_dashboard_api_layout[DASHBOARD_FIELD_COUNT] = {
    [DASHBOARD_FIELD_BACKGROUND]       = DASHBOARD_FILL(  0,   0, 800, 480, DASHBOARD_COLOR_SCREEN),

    [DASHBOARD_FIELD_MISSION_LABEL]    = DASHBOARD_LABEL(  1,   1, 230,  38, 20, 10, "MISSION"),
    [DASHBOARD_FIELD_MISSION]          = DASHBOARD_VALUE(  1,  39, 230,  56, 40,  0),
    [DASHBOARD_FIELD_STATE_LABEL]      = DASHBOARD_LABEL(233,   1, 334,  38, 20, 10, "STATE"),
    [DASHBOARD_FIELD_STATE]            = DASHBOARD_VALUE(233,  39, 334,  56, 40,  0),
    [DASHBOARD_FIELD_LAP_LABEL]        = DASHBOARD_LABEL(569,   1, 230,  26, 20,  6, "LAP --"),
    [DASHBOARD_FIELD_LAP_DELTA]        = DASHBOARD_VALUE(569,  27, 230,  53, 40,  0),
    [DASHBOARD_FIELD_LAP_STRIP]        = DASHBOARD_FILL(569,  80, 230,  15, DASHBOARD_COLOR_CELL),
    [DASHBOARD_FIELD_MICROSECTOR_FIRST + 0U] = DASHBOARD_SECTOR_HIDDEN,
    [DASHBOARD_FIELD_MICROSECTOR_FIRST + 1U] = DASHBOARD_SECTOR_HIDDEN,
    [DASHBOARD_FIELD_MICROSECTOR_FIRST + 2U] = DASHBOARD_SECTOR_HIDDEN,
    [DASHBOARD_FIELD_MICROSECTOR_FIRST + 3U] = DASHBOARD_SECTOR_HIDDEN,
    [DASHBOARD_FIELD_MICROSECTOR_FIRST + 4U] = DASHBOARD_SECTOR_HIDDEN,
    [DASHBOARD_FIELD_MICROSECTOR_FIRST + 5U] = DASHBOARD_SECTOR_HIDDEN,
    [DASHBOARD_FIELD_MICROSECTOR_FIRST + 6U] = DASHBOARD_SECTOR_HIDDEN,
    [DASHBOARD_FIELD_MICROSECTOR_FIRST + 7U] = DASHBOARD_SECTOR_HIDDEN,
    [DASHBOARD_FIELD_MICROSECTOR_FIRST + 8U] = DASHBOARD_SECTOR_HIDDEN,
    [DASHBOARD_FIELD_MICROSECTOR_FIRST + 9U] = DASHBOARD_SECTOR_HIDDEN,
    [DASHBOARD_FIELD_MICROSECTOR_FIRST + 10U] = DASHBOARD_SECTOR_HIDDEN,
    [DASHBOARD_FIELD_MICROSECTOR_FIRST + 11U] = DASHBOARD_SECTOR_HIDDEN,
    [DASHBOARD_FIELD_MICROSECTOR_FIRST + 12U] = DASHBOARD_SECTOR_HIDDEN,
    [DASHBOARD_FIELD_MICROSECTOR_FIRST + 13U] = DASHBOARD_SECTOR_HIDDEN,
    [DASHBOARD_FIELD_MICROSECTOR_FIRST + 14U] = DASHBOARD_SECTOR_HIDDEN,
    [DASHBOARD_FIELD_MICROSECTOR_FIRST + 15U] = DASHBOARD_SECTOR_HIDDEN,

    [DASHBOARD_FIELD_HV_LABEL]         = DASHBOARD_LABEL(  1,  97, 230,  35, 20,  7, "HV"),
    [DASHBOARD_FIELD_HV_SOC]           = DASHBOARD_VALUE(  1, 132, 230,  72, 56,  0),
    [DASHBOARD_FIELD_HV_TEMPERATURE]   = DASHBOARD_VALUE(  1, 204, 230,  33, 22,  0),
    [DASHBOARD_FIELD_LV_LABEL]         = DASHBOARD_LABEL(  1, 239, 230,  39, 20, 15, "LV"),
    [DASHBOARD_FIELD_LV_SOC]           = DASHBOARD_VALUE(  1, 278, 230,  63, 40,  0),

    [DASHBOARD_FIELD_SPEED]            = DASHBOARD_VALUE(233,  97, 334, 138, 112, 2),
    [DASHBOARD_FIELD_SPEED_UNIT]       = DASHBOARD_LABEL(233, 235, 334,  26, 20,  0, "KM/H"),
    [DASHBOARD_FIELD_SHUTDOWN_LABEL]   = DASHBOARD_LABEL(233, 263, 334,  29, 16, 10, "SHUTDOWN"),
    [DASHBOARD_FIELD_SHUTDOWN]         = DASHBOARD_VALUE(233, 292, 334,  49, 32,  0),

    [DASHBOARD_FIELD_MOTOR_LABEL]      = DASHBOARD_LABEL(569,  97, 230,  28, 16,  9, "MOTOR MAX"),
    [DASHBOARD_FIELD_MOTOR]            = DASHBOARD_VALUE(569, 125, 230,  52, 36,  0),
    [DASHBOARD_FIELD_INVERTER_LABEL]   = DASHBOARD_LABEL(569, 179, 230,  28, 16,  9, "INVERTER MAX"),
    [DASHBOARD_FIELD_INVERTER]         = DASHBOARD_VALUE(569, 207, 230,  52, 36,  0),
    [DASHBOARD_FIELD_BRAKE_BIAS_LABEL] = DASHBOARD_LABEL(569, 261, 230,  28, 16,  9, "BRAKE BIAS"),
    [DASHBOARD_FIELD_BRAKE_BIAS]       = DASHBOARD_VALUE(569, 289, 230,  52, 36,  0),

    [DASHBOARD_FIELD_POWER_LABEL]      = DASHBOARD_LABEL(  1, 343, 198,  25, 16,  6, "POWER"),
    [DASHBOARD_FIELD_POWER]            = DASHBOARD_VALUE(  1, 368, 198,  53, 40,  0),
    [DASHBOARD_FIELD_REGEN_LABEL]      = DASHBOARD_LABEL(201, 343, 198,  25, 16,  6, "REGEN"),
    [DASHBOARD_FIELD_REGEN]            = DASHBOARD_VALUE(201, 368, 198,  53, 40,  0),
    [DASHBOARD_FIELD_TORQUE_LABEL]     = DASHBOARD_LABEL(401, 343, 198,  25, 16,  6, "TORQUE"),
    [DASHBOARD_FIELD_TORQUE]           = DASHBOARD_VALUE(401, 368, 198,  53, 40,  0),
    [DASHBOARD_FIELD_SLIP_LABEL]       = DASHBOARD_LABEL(601, 343, 198,  25, 16,  6, "SLIP"),
    [DASHBOARD_FIELD_SLIP]             = DASHBOARD_VALUE(601, 368, 198,  53, 40,  0),

    [DASHBOARD_FIELD_BRAKE_LABEL]      = DASHBOARD_LABEL(  1, 423, 118,  22, 16,  4, "BRAKE"),
    [DASHBOARD_FIELD_BRAKE]            = DASHBOARD_VALUE(  1, 445, 118,  34, 24,  0),
    [DASHBOARD_FIELD_PEDAL_PANEL]      = DASHBOARD_FILL(119, 423, 562,  56, DASHBOARD_COLOR_CELL),
    [DASHBOARD_FIELD_PEDAL_TRACK]      = DASHBOARD_FILL(120, 431, 560,  40, DASHBOARD_COLOR_TRACK),
    [DASHBOARD_FIELD_BRAKE_BAR]        = DASHBOARD_FILL(398, 435,   1,  32, DASHBOARD_COLOR_TRACK),
    [DASHBOARD_FIELD_THROTTLE_BAR]     = DASHBOARD_FILL(403, 435,   1,  32, DASHBOARD_COLOR_TRACK),
    [DASHBOARD_FIELD_PEDAL_CENTER]     = DASHBOARD_FILL(DASHBOARD_PEDAL_CENTER_X, 427, 4, 48, STYLE_WHITE),
    [DASHBOARD_FIELD_THROTTLE_LABEL]   = DASHBOARD_LABEL(681, 423, 118,  22, 16,  4, "THROTTLE"),
    [DASHBOARD_FIELD_THROTTLE]         = DASHBOARD_VALUE(681, 445, 118,  34, 24,  0),
};
// clang-format on

/*!
 * \brief Set a field's text, flagging its box only on a real change.
 */
__attribute__((format(printf, 3, 4))) EAGLETRT_STATIC void prv_dashboard_api_format_field(struct DashboardHandler *handler, enum DashboardFieldId field_id, const char *fmt, ...) {
    char scratch[DASHBOARD_TEXT_BUFFER_SIZE];
    va_list args;
    va_start(args, fmt);
    const int written = vsnprintf(scratch, sizeof(scratch), fmt, args);
    va_end(args);
    if (written < 0 || strncmp(scratch, handler->text[field_id], DASHBOARD_TEXT_BUFFER_SIZE) == 0) {
        return;
    }
    memcpy(handler->text[field_id], scratch, sizeof(scratch));
    handler->boxes[field_id].updated = true;
}

/*!
 * \brief Set a field's background and text colours, flagging its box only on a real change.
 */
EAGLETRT_STATIC void prv_dashboard_api_set_colors(struct DashboardHandler *handler, enum DashboardFieldId field_id, uint32_t background_argb, uint32_t text_argb) {
    struct Box *box = &handler->boxes[field_id];
    if (box->color.argb == background_argb && handler->labels[field_id].color.argb == text_argb) {
        return;
    }
    box->color.argb = background_argb;
    handler->labels[field_id].color.argb = text_argb;
    box->updated = true;
}

/*!
 * \brief Text colour of a value against a "higher is worse" warning/error pair.
 */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
EAGLETRT_STATIC uint32_t prv_dashboard_api_high_color(int32_t value, int32_t warning, int32_t error) {
    if (value >= error) {
        return DASHBOARD_COLOR_ERROR;
    }
    return (value >= warning) ? DASHBOARD_COLOR_WARNING : DASHBOARD_COLOR_VALUE;
}

/*!
 * \brief Show a temperature, "--" when stale.
 */
EAGLETRT_STATIC void prv_dashboard_api_temperature(struct DashboardHandler *handler, enum DashboardFieldId field_id, bool stale, int16_t celsius, int32_t warning, int32_t error) {
    if (stale) {
        prv_dashboard_api_format_field(handler, field_id, "%s", DASHBOARD_NO_VALUE);
        prv_dashboard_api_set_colors(handler, field_id, DASHBOARD_COLOR_CELL, DASHBOARD_COLOR_VALUE);
        return;
    }
    prv_dashboard_api_format_field(handler, field_id, "%" PRId16 "°C", celsius);
    prv_dashboard_api_set_colors(handler, field_id, DASHBOARD_COLOR_CELL, prv_dashboard_api_high_color(celsius, warning, error));
}

/*!
 * \brief Show a 0..100 percentage, "--" when stale.
 */
EAGLETRT_STATIC void prv_dashboard_api_percent(struct DashboardHandler *handler, enum DashboardFieldId field_id, bool stale, uint8_t percent) {
    if (stale) {
        prv_dashboard_api_format_field(handler, field_id, "%s", DASHBOARD_NO_VALUE);
        return;
    }
    prv_dashboard_api_format_field(handler, field_id, "%" PRIu8 "%%", (uint8_t)EAGLETRT_API_MIN(percent, 100U));
}

/*!
 * \brief Colour of a UIDataLevel.
 */
EAGLETRT_STATIC uint32_t prv_dashboard_api_level_color(enum UIDataLevel level) {
    switch (level) {
        case UI_DATA_LEVEL_MUTED:
            return DASHBOARD_COLOR_LABEL;
        case UI_DATA_LEVEL_OK:
            return DASHBOARD_COLOR_ALL_OK;
        case UI_DATA_LEVEL_WARNING:
            return DASHBOARD_COLOR_WARNING;
        case UI_DATA_LEVEL_ERROR:
            return DASHBOARD_COLOR_ERROR;
        case UI_DATA_LEVEL_AS:
            return DASHBOARD_COLOR_PTT;
        case UI_DATA_LEVEL_NEUTRAL:
        default:
            return DASHBOARD_COLOR_VALUE;
    }
}

/*!
 * \brief Lap number and delta to the best lap: green faster, red slower; for 2 s after a
 *     lap ends, the time of that lap instead of the delta (white).
 */
EAGLETRT_STATIC void prv_dashboard_api_lap(struct DashboardHandler *handler, const struct UIData *ui_data, bool stale) {
    if (stale) {
        prv_dashboard_api_format_field(handler, DASHBOARD_FIELD_LAP_LABEL, "%s", "LAP " DASHBOARD_NO_VALUE);
        prv_dashboard_api_format_field(handler, DASHBOARD_FIELD_LAP_DELTA, "%s", DASHBOARD_NO_VALUE);
        prv_dashboard_api_set_colors(handler, DASHBOARD_FIELD_LAP_DELTA, DASHBOARD_COLOR_CELL, DASHBOARD_COLOR_VALUE);
        return;
    }
    constexpr int32_t ms_per_second = 1000;
    prv_dashboard_api_format_field(handler, DASHBOARD_FIELD_LAP_LABEL, "LAP %" PRIu8, ui_data->lap_current);
    if (ui_data->last_lap_shown != 0U) {
        constexpr uint32_t ms_per_minute = 60000U;
        const uint32_t lap = ui_data->last_lap_ms;
        prv_dashboard_api_format_field(handler, DASHBOARD_FIELD_LAP_DELTA, "%" PRIu32 ":%02" PRIu32 ".%03" PRIu32, lap / ms_per_minute, (lap % ms_per_minute) / 1000U, lap % 1000U);
        prv_dashboard_api_set_colors(handler, DASHBOARD_FIELD_LAP_DELTA, DASHBOARD_COLOR_CELL, DASHBOARD_COLOR_VALUE);
        return;
    }
    const int32_t delta = ui_data->lap_delta_ms;
    const int32_t magnitude = (delta < 0) ? -delta : delta;
    const char *sign = (delta < 0) ? "-" : ((delta > 0) ? "+" : "");
    uint32_t argb = DASHBOARD_COLOR_VALUE;
    if (delta != 0) {
        argb = (delta < 0) ? DASHBOARD_COLOR_ALL_OK : DASHBOARD_COLOR_ERROR;
    }
    prv_dashboard_api_format_field(handler, DASHBOARD_FIELD_LAP_DELTA, "%s%" PRId32 ".%03" PRId32, sign, magnitude / ms_per_second, magnitude % ms_per_second);
    prv_dashboard_api_set_colors(handler, DASHBOARD_FIELD_LAP_DELTA, DASHBOARD_COLOR_CELL, argb);
}

/*!
 * \brief Shutdown cell: green CLOSED; when open the whole cell red with the
 *     first open node (the cause, from the shutdown module); "--" while sdEnd
 *     is stale. With sdEnd read there is always a cause: "SD END" when no node
 *     before it with a reading is open.
 */
EAGLETRT_STATIC void prv_dashboard_api_shutdown(struct DashboardHandler *handler, const struct UIData *ui_data) {
    const bool stale = (ui_data->stale & UI_DATA_STALE_BIT(UI_DATA_SOURCE_SHUTDOWN)) != 0U;
    struct ShutdownChain chain;
    EAGLETRT_API_UNUSED(ui_data_api_shutdown(ui_data, &chain));
    const bool closed = chain.state[SHUTDOWN_NODE_SD_END] == SHUTDOWN_STATE_CLOSED;
    const bool open = !stale && !closed;
    const uint32_t background = open ? DASHBOARD_COLOR_ERROR : DASHBOARD_COLOR_CELL;
    uint32_t value_argb = DASHBOARD_COLOR_VALUE;
    if (!stale && closed) {
        value_argb = DASHBOARD_COLOR_ALL_OK;
    }
    prv_dashboard_api_format_field(handler, DASHBOARD_FIELD_SHUTDOWN, "%s", stale ? DASHBOARD_NO_VALUE : (closed ? "CLOSED" : shutdown_api_node_name(chain.cause)));
    prv_dashboard_api_set_colors(handler, DASHBOARD_FIELD_SHUTDOWN, background, value_argb);
    prv_dashboard_api_set_colors(handler, DASHBOARD_FIELD_SHUTDOWN_LABEL, background, open ? DASHBOARD_COLOR_VALUE : DASHBOARD_COLOR_LABEL);
}

/*!
 * \brief Place one pedal bar; a 0 % bar is a 1 px box in the track colour.
 *
 * \retval true if its geometry or colour changed.
 */
EAGLETRT_STATIC bool prv_dashboard_api_place_bar(struct Box *bar, uint16_t x, uint16_t width, uint32_t argb) {
    if (bar->rect.x == x && bar->rect.width == width && bar->color.argb == argb) {
        return false;
    }
    bar->rect.x = x;
    bar->rect.width = width;
    bar->color.argb = argb;
    return true;
}

/*!
 * \brief Microsector bars: SectorInfo.count of them share the strip, coloured by status; none while the lap data is stale.
 */
EAGLETRT_STATIC void prv_dashboard_api_sectors(struct DashboardHandler *handler, const struct UIData *ui_data, bool stale) {
    static const uint32_t colors[] = {
        [CAN_PRIMARY_SECTOR_STATUS_INVALID] = DASHBOARD_COLOR_SECTOR,
        [CAN_PRIMARY_SECTOR_STATUS_SLOW] = DASHBOARD_COLOR_WARNING,
        [CAN_PRIMARY_SECTOR_STATUS_FAST] = DASHBOARD_COLOR_ALL_OK,
        [CAN_PRIMARY_SECTOR_STATUS_BEST] = DASHBOARD_COLOR_SECTOR_BEST,
    };
    const uint8_t count = stale ? 0U : (uint8_t)EAGLETRT_API_MIN(ui_data->sector_count, UI_DATA_SECTOR_MAX);
    const uint16_t width = (count == 0U) ? 0U : (uint16_t)((DASHBOARD_SECTOR_SPAN - (DASHBOARD_SECTOR_GAP * (count - 1U))) / count);
    bool moved = false;
    for (uint8_t i = 0U; i < UI_DATA_SECTOR_MAX; i++) {
        struct Box *bar = &handler->boxes[DASHBOARD_FIELD_MICROSECTOR_FIRST + i];
        uint16_t x = DASHBOARD_SECTOR_HIDDEN_X;
        uint16_t w = 1U;
        uint32_t argb = DASHBOARD_COLOR_CELL;
        if (i < count) {
            const uint8_t status = ui_data->sector_status[i];
            x = (uint16_t)(DASHBOARD_SECTOR_X + (i * (width + DASHBOARD_SECTOR_GAP)));
            w = width;
            argb = (status < (sizeof(colors) / sizeof(colors[0]))) ? colors[status] : DASHBOARD_COLOR_SECTOR;
        }
        const bool resized = bar->rect.x != x || bar->rect.width != w;
        if (prv_dashboard_api_place_bar(bar, x, w, argb)) {
            bar->updated = true;
            moved = moved || resized;
        }
    }
    if (moved) {
        // A bar that moved or went away leaves its old pixels: redraw the strip, then every bar on top.
        handler->boxes[DASHBOARD_FIELD_LAP_STRIP].updated = true;
        for (uint8_t i = 0U; i < UI_DATA_SECTOR_MAX; i++) {
            handler->boxes[DASHBOARD_FIELD_MICROSECTOR_FIRST + i].updated = true;
        }
    }
}

/*!
 * \brief Pedal values and bars: brake grows left, throttle right of the centre marker.
 *
 * \details A bar that shrinks leaves its old pixels on the track, so any bar
 *     change redraws the track, both bars and the marker (in that order).
 */
EAGLETRT_STATIC void prv_dashboard_api_pedals(struct DashboardHandler *handler, const struct UIData *ui_data, bool brake_stale, bool throttle_stale) {
    prv_dashboard_api_percent(handler, DASHBOARD_FIELD_BRAKE, brake_stale, ui_data->brake_percent);
    prv_dashboard_api_percent(handler, DASHBOARD_FIELD_THROTTLE, throttle_stale, ui_data->throttle_percent);
    prv_dashboard_api_set_colors(handler, DASHBOARD_FIELD_BRAKE, DASHBOARD_COLOR_CELL, brake_stale ? DASHBOARD_COLOR_VALUE : DASHBOARD_COLOR_ERROR);
    prv_dashboard_api_set_colors(handler, DASHBOARD_FIELD_THROTTLE, DASHBOARD_COLOR_CELL, throttle_stale ? DASHBOARD_COLOR_VALUE : DASHBOARD_COLOR_ALL_OK);

    const uint16_t brake = brake_stale ? 0U : (uint16_t)((EAGLETRT_API_MIN(ui_data->brake_percent, 100U) * DASHBOARD_PEDAL_BAR_MAX) / 100U);
    const uint16_t throttle = throttle_stale ? 0U : (uint16_t)((EAGLETRT_API_MIN(ui_data->throttle_percent, 100U) * DASHBOARD_PEDAL_BAR_MAX) / 100U);
    bool changed = prv_dashboard_api_place_bar(&handler->boxes[DASHBOARD_FIELD_BRAKE_BAR],
                                               (uint16_t)(DASHBOARD_PEDAL_CENTER_X - EAGLETRT_API_MAX(brake, 1U)),
                                               (uint16_t)EAGLETRT_API_MAX(brake, 1U),
                                               (brake > 0U) ? DASHBOARD_COLOR_ERROR : DASHBOARD_COLOR_TRACK);
    changed = prv_dashboard_api_place_bar(&handler->boxes[DASHBOARD_FIELD_THROTTLE_BAR],
                                          DASHBOARD_PEDAL_BAR_X,
                                          (uint16_t)EAGLETRT_API_MAX(throttle, 1U),
                                          (throttle > 0U) ? DASHBOARD_COLOR_ALL_OK : DASHBOARD_COLOR_TRACK) ||
              changed;
    if (changed) {
        handler->boxes[DASHBOARD_FIELD_PEDAL_TRACK].updated = true;
        handler->boxes[DASHBOARD_FIELD_BRAKE_BAR].updated = true;
        handler->boxes[DASHBOARD_FIELD_THROTTLE_BAR].updated = true;
        handler->boxes[DASHBOARD_FIELD_PEDAL_CENTER].updated = true;
    }
}

enum DashboardReturnCode dashboard_api_init(struct DashboardHandler *handler) {
    if (handler == NULL) {
        return DASHBOARD_RC_NULL_POINTER;
    }
    memset(handler, 0, sizeof(*handler));

    for (uint8_t i = 0U; i < DASHBOARD_FIELD_COUNT; i++) {
        const struct DashboardFieldLayout *layout = &prv_dashboard_api_layout[i];
        struct Label *label = NULL;
        if (layout->initial_text != NULL) {
            (void)snprintf(handler->text[i], DASHBOARD_TEXT_BUFFER_SIZE, "%s", layout->initial_text);
            label = &handler->labels[i];
            if (label_api_init(label, handler->text[i], (int16_t)(layout->rect.width / 2U), layout->offset_y, &font_inter, layout->font_size, FONT_ALIGN_CENTER, (struct Color){ .argb = layout->text_argb }) != RASTER_RC_OK) {
                return DASHBOARD_RC_ERROR;
            }
        }
        if (box_api_init(&handler->boxes[i], i, layout->rect, (struct Color){ .argb = layout->background_argb }, label) != RASTER_RC_OK) {
            return DASHBOARD_RC_ERROR;
        }
        handler->boxes[i].updated = true;
    }
    return DASHBOARD_RC_OK;
}

enum DashboardReturnCode dashboard_api_sync(struct DashboardHandler *handler, const struct UIData *ui_data) {
    if (handler == NULL || ui_data == NULL) {
        return DASHBOARD_RC_NULL_POINTER;
    }
    const uint64_t stale = ui_data->stale;
#define DASHBOARD_STALE(source) ((stale & UI_DATA_STALE_BIT(source)) != 0U)

    const uint32_t mission_background = (ui_data->ptt != 0U) ? DASHBOARD_COLOR_PTT : DASHBOARD_COLOR_CELL;
    prv_dashboard_api_format_field(handler, DASHBOARD_FIELD_MISSION, "%s", DASHBOARD_MISSION_MANUAL);
    prv_dashboard_api_set_colors(handler, DASHBOARD_FIELD_MISSION, mission_background, DASHBOARD_COLOR_VALUE);
    prv_dashboard_api_set_colors(handler, DASHBOARD_FIELD_MISSION_LABEL, mission_background, DASHBOARD_COLOR_LABEL);

    enum UIDataLevel state_level = UI_DATA_LEVEL_NEUTRAL;
    prv_dashboard_api_format_field(handler, DASHBOARD_FIELD_STATE, "%s", ui_data_api_ecu_state_name(ui_data->ecu_state, &state_level));
    prv_dashboard_api_set_colors(handler, DASHBOARD_FIELD_STATE, DASHBOARD_COLOR_CELL, prv_dashboard_api_level_color(state_level));

    prv_dashboard_api_lap(handler, ui_data, DASHBOARD_STALE(UI_DATA_SOURCE_LAP));
    prv_dashboard_api_sectors(handler, ui_data, DASHBOARD_STALE(UI_DATA_SOURCE_LAP));

    prv_dashboard_api_percent(handler, DASHBOARD_FIELD_HV_SOC, DASHBOARD_STALE(UI_DATA_SOURCE_HV_SOC), ui_data->soc);
    uint32_t soc_argb = DASHBOARD_COLOR_VALUE;
    if (!DASHBOARD_STALE(UI_DATA_SOURCE_HV_SOC) && ui_data->soc <= DASHBOARD_THRESHOLD_HV_SOC_PERCENT_ERROR) {
        soc_argb = DASHBOARD_COLOR_ERROR;
    } else if (!DASHBOARD_STALE(UI_DATA_SOURCE_HV_SOC) && ui_data->soc <= DASHBOARD_THRESHOLD_HV_SOC_PERCENT_WARNING) {
        soc_argb = DASHBOARD_COLOR_WARNING;
    }
    prv_dashboard_api_set_colors(handler, DASHBOARD_FIELD_HV_SOC, DASHBOARD_COLOR_CELL, soc_argb);
    prv_dashboard_api_temperature(handler, DASHBOARD_FIELD_HV_TEMPERATURE, DASHBOARD_STALE(UI_DATA_SOURCE_HV_TEMP), ui_data->hv_temp, DASHBOARD_THRESHOLD_HV_TEMP_CELSIUS_WARNING, DASHBOARD_THRESHOLD_HV_TEMP_CELSIUS_ERROR);
    prv_dashboard_api_percent(handler, DASHBOARD_FIELD_LV_SOC, DASHBOARD_STALE(UI_DATA_SOURCE_LV_SOC), ui_data->lv_soc);

    if (DASHBOARD_STALE(UI_DATA_SOURCE_SPEED)) {
        prv_dashboard_api_format_field(handler, DASHBOARD_FIELD_SPEED, "%s", DASHBOARD_NO_VALUE);
    } else {
        prv_dashboard_api_format_field(handler, DASHBOARD_FIELD_SPEED, "%" PRIu16, ui_data->speed_kmh);
    }
    prv_dashboard_api_shutdown(handler, ui_data);

    const int16_t motor = EAGLETRT_API_MAX(EAGLETRT_API_MAX(ui_data->motor_fl_temp, ui_data->motor_fr_temp), EAGLETRT_API_MAX(ui_data->motor_rl_temp, ui_data->motor_rr_temp));
    prv_dashboard_api_temperature(handler, DASHBOARD_FIELD_MOTOR, DASHBOARD_STALE(UI_DATA_SOURCE_MOTOR), motor, DASHBOARD_THRESHOLD_MOTOR_TEMPERATURE_CELSIUS_WARNING, DASHBOARD_THRESHOLD_MOTOR_TEMPERATURE_CELSIUS_ERROR);
    prv_dashboard_api_temperature(handler, DASHBOARD_FIELD_INVERTER, DASHBOARD_STALE(UI_DATA_SOURCE_INVERTER), ui_data->inverter_temp, DASHBOARD_THRESHOLD_INVERTER_TEMPERATURE_CELSIUS_WARNING, DASHBOARD_THRESHOLD_INVERTER_TEMPERATURE_CELSIUS_ERROR);
    prv_dashboard_api_percent(handler, DASHBOARD_FIELD_BRAKE_BIAS, DASHBOARD_STALE(UI_DATA_SOURCE_BRAKE_BIAS), (uint8_t)EAGLETRT_API_CLAMP(lroundf(ui_data->pedals.bias), 0L, 100L));

    // The maps the ECU applies (D58), not the wheel's own parameters.
    const bool maps_stale = DASHBOARD_STALE(UI_DATA_SOURCE_CONTROL_MAPS);
    if (maps_stale) {
        prv_dashboard_api_format_field(handler, DASHBOARD_FIELD_POWER, "%s", DASHBOARD_NO_VALUE);
        prv_dashboard_api_format_field(handler, DASHBOARD_FIELD_REGEN, "%s", DASHBOARD_NO_VALUE);
        prv_dashboard_api_format_field(handler, DASHBOARD_FIELD_TORQUE, "%s", DASHBOARD_NO_VALUE);
        prv_dashboard_api_format_field(handler, DASHBOARD_FIELD_SLIP, "%s", DASHBOARD_NO_VALUE);
    } else {
        prv_dashboard_api_format_field(handler, DASHBOARD_FIELD_POWER, "%" PRIu8, ui_data->power);
        prv_dashboard_api_format_field(handler, DASHBOARD_FIELD_REGEN, "%" PRIu8, ui_data->regen);
        prv_dashboard_api_format_field(handler, DASHBOARD_FIELD_TORQUE, "%" PRIu8, ui_data->torque);
        prv_dashboard_api_format_field(handler, DASHBOARD_FIELD_SLIP, "%s", (ui_data->slip_on != 0U) ? "ON" : "OFF");
    }
    prv_dashboard_api_set_colors(handler, DASHBOARD_FIELD_SLIP, DASHBOARD_COLOR_CELL, (!maps_stale && ui_data->slip_on != 0U) ? DASHBOARD_COLOR_ALL_OK : DASHBOARD_COLOR_VALUE);

    prv_dashboard_api_pedals(handler, ui_data, DASHBOARD_STALE(UI_DATA_SOURCE_BRAKE), DASHBOARD_STALE(UI_DATA_SOURCE_THROTTLE));
#undef DASHBOARD_STALE
    return DASHBOARD_RC_OK;
}
