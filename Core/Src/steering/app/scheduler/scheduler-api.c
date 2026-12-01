/*!
 * \file scheduler-api.c
 * \date 2026-10-16
 * \authors Alessandro Bridi [ale.bridi15@gmail.com]
 * \ingroup Core
 *
 * \brief Implementation of the cooperative task scheduler.
 */

#include "app/scheduler/scheduler-api.h"

#include "can/bus/can-communications-api.h"
#include "can/router/can-communications-router-api.h"
#include "can-primary.h"
#include "can-version.h"
#include "eagletrt-api.h"
#include "can/flash-monitor/flash-monitor-api.h"
#include "can/identity/identity-api.h"
#include "inputs/events/input-events-api.h"
#include "inputs/router/input-router-api.h"
#include "util/logger/logger-api.h"
#include "inputs/parameters/parameters-api.h"
#include "ui/screen/screen-api.h"
#include "tasks-api.h"
#include "util/timeout/timeout-api.h"
#include "ui/data/ui-data-api.h"
#include "app/fsm/wheel-fsm-api.h"

#include <inttypes.h>
#include <string.h>

static_assert(SCHEDULER_TASK_COUNT <= TASKS_MAX_COUNT, "libtimebase cannot hold every scheduler task");
static_assert(FLASH_MONITOR_TIMEOUT_COUNT + INPUT_EVENTS_TIMEOUT_COUNT + POPUP_TIMEOUT_COUNT + WHEEL_FSM_TIMEOUT_COUNT + CAN_COMMUNICATIONS_ROUTER_TIMEOUT_COUNT + SCHEDULER_TIMEOUT_COUNT <= TIMEOUT_MAX_COUNT, "the timeout pool cannot hold every timeout");

/*!
 * \brief Body of a task, called with the tick of the current routine call.
 */
typedef void (*scheduler_task_function)(uint32_t tick_ms);

/*!
 * \brief Period, start offset and body of one task.
 */
struct SchedulerTask {
    uint16_t interval_ms;             /*!< Time between two executions */
    uint16_t start_ms;                /*!< Delay of the first execution after init (staggering) */
    scheduler_task_function function; /*!< Task body */
};

EAGLETRT_STATIC struct SchedulerHandler scheduler_handler;

/*!
 * \brief Mirror a parameter transition into the UI snapshot.
 *
 * \details Only PTT: the control maps on the dashboard come from the ECU's
 *     ControlMaps report (D58), written by the router.
 *
 * \param parameter_id Parameter that changed.
 * \param value New value of the parameter.
 */
EAGLETRT_STATIC void prv_scheduler_api_sync_parameter_to_ui(enum InputsSharedParameterID parameter_id, uint8_t value) {
    // The control maps on the dashboard are the ones the ECU reports (D58), not the wheel's.
    if (parameter_id == INPUTS_SHARED_PARAMETER_ID_PTT) {
        ui_data_api_get()->ptt = value;
    }
}

/*!
 * \brief Parameters on-change hook: bus, dashboard and popup.
 *
 * \details Wired by the scheduler itself (not by main), so the wheel and the
 *     PC simulator react to inputs in exactly the same way.
 *
 * \param parameter_id Parameter that changed.
 * \param value New value of the parameter.
 *
 * \retval true if every consumer accepted the change.
 * \retval false if the CAN queue or the popup rejected it.
 */
EAGLETRT_STATIC bool prv_scheduler_api_on_parameter_change(enum InputsSharedParameterID parameter_id, uint8_t value) {
    // Every transition goes on the bus, shared with the UI or not: TS-on
    // and PTT are exactly the two that never reach the popup.
    if (can_communications_router_api_on_parameter_change(parameter_id, value) != CAN_COMMUNICATION_RC_OK) {
        return false;
    }

    // Every parameter reaches the dashboard; parameters_api_is_shared only
    // decides which ones additionally raise the popup. PTT is the case that
    // matters: it never pops up, but it does tint the SCENARIO header.
    prv_scheduler_api_sync_parameter_to_ui(parameter_id, value);

    if (!parameters_api_is_shared(parameter_id)) {
        return true;
    }

    // Same time base as the render task that checks the popup timeout.
    return screen_api_on_parameter_change(parameter_id, value) == SCREEN_RC_OK;
}

/*!
 * \brief The ECU has reported its mission: INIT may leave the boot logo (D57).
 */
EAGLETRT_STATIC bool prv_scheduler_api_mission_known(void) {
    return ui_data_api_get()->mission_known != 0U;
}

EAGLETRT_STATIC void prv_scheduler_api_task_can_rx(uint32_t tick_ms) {
    EAGLETRT_API_UNUSED(tick_ms);
    EAGLETRT_API_UNUSED(can_communications_api_process_rx(CAN_COMMUNICATION_NETWORK_PRIMARY));
    EAGLETRT_API_UNUSED(can_communications_api_process_rx(CAN_COMMUNICATION_NETWORK_SECONDARY));
}

EAGLETRT_STATIC void prv_scheduler_api_task_inputs(uint32_t tick_ms) {
    // D10, D14: driver controls, PTT and TS-on only while the car is in manual,
    // refreshed right before the inputs are read.
    const bool manual = (ui_data_api_get()->autonomous == 0U);
    input_router_api_set_filter((struct InputRouterFilter){ .parameters = manual, .ptt = manual, .ts_on = manual });
    // Long presses and combo windows are timeouts, run by the scheduler routine.
    scheduler_handler.config.poll_inputs(tick_ms);
}

EAGLETRT_STATIC void prv_scheduler_api_task_fsm(uint32_t tick_ms) {
    EAGLETRT_API_UNUSED(tick_ms);
    EAGLETRT_API_UNUSED(wheel_fsm_api_run_state());
}

EAGLETRT_STATIC void prv_scheduler_api_task_can_control_maps(uint32_t tick_ms) {
    EAGLETRT_API_UNUSED(tick_ms);
    EAGLETRT_API_UNUSED(can_communications_router_api_send_control_maps());
}

EAGLETRT_STATIC void prv_scheduler_api_task_can_button_status(uint32_t tick_ms) {
    EAGLETRT_API_UNUSED(tick_ms);
    EAGLETRT_API_UNUSED(can_communications_router_api_send_button_status());
}

EAGLETRT_STATIC void prv_scheduler_api_task_can_fsm_status(uint32_t tick_ms) {
    EAGLETRT_API_UNUSED(tick_ms);
    const enum CanPrimarySteeringWheelStatus status = wheel_fsm_api_get_can_status(wheel_fsm_api_get_state());
    const struct UIData *ui_data = ui_data_api_get();
    // Never on the bus before the ECU has reported its mission (D57); then the wheel asks for that same
    // mission until it has a mission page (#11). AsMissions and AsMissionsSet share their values.
    if (ui_data->mission_known != 0U) {
        EAGLETRT_API_UNUSED(identity_api_send_state(status, (enum CanPrimaryAsMissionsSet)ui_data->mission));
    }
    // The SW debug tab's own row: what this board reports about itself.
    ui_data_api_get()->boards[UI_DATA_BOARD_STEERING_WHEEL] = (struct UIDataBoardInfo){
        .commit = IDENTITY_VERSION_INFO_COMMIT_HASH,
        .libcan = { (uint16_t)can_version_major, (uint16_t)can_version_minor, (uint16_t)can_version_patch },
        .status = (uint8_t)status,
        .known = UI_DATA_BOARD_KNOWN_COMMIT | UI_DATA_BOARD_KNOWN_LIBCAN,
    };
}

EAGLETRT_STATIC void prv_scheduler_api_task_can_version(uint32_t tick_ms) {
    EAGLETRT_API_UNUSED(tick_ms);
    EAGLETRT_API_UNUSED(identity_api_send_version());
    EAGLETRT_API_UNUSED(identity_api_send_libcan_version());
}

EAGLETRT_STATIC void prv_scheduler_api_task_can_tx(uint32_t tick_ms) {
    EAGLETRT_API_UNUSED(tick_ms);
    EAGLETRT_API_UNUSED(can_communications_api_process_tx(CAN_COMMUNICATION_NETWORK_PRIMARY));
    EAGLETRT_API_UNUSED(can_communications_api_process_tx(CAN_COMMUNICATION_NETWORK_SECONDARY));
}

/*!
 * \brief Select the view of a mode.
 *
 * \param state The mode.
 *
 * \return What screen_api_set_view returned.
 */
EAGLETRT_STATIC enum ScreenReturnCode prv_scheduler_api_show_mode(enum WheelFsmState state) {
    switch (state) {
        case WHEEL_FSM_STATE_INIT:
        case WHEEL_FSM_STATE_SCREEN_SAVER:
            return screen_api_set_view(SCREEN_VIEW_LOGO, NULL);
        case WHEEL_FSM_STATE_MENU:
            // TODO(#11): the mission page.
            return screen_api_menu_is_mission_open() ? screen_api_set_view(SCREEN_VIEW_PLACEHOLDER, "MISSION") : screen_api_set_view(SCREEN_VIEW_MENU, NULL);
        case WHEEL_FSM_STATE_DEBUG:
            return screen_api_set_view(SCREEN_VIEW_DEBUG, NULL); // TODO(#13): the other tabs
        case WHEEL_FSM_STATE_CALIBRATION:
            return screen_api_set_view(SCREEN_VIEW_PLACEHOLDER, "CALIBRATIONS"); // TODO(#14)
        case WHEEL_FSM_STATE_FLASH:
            return screen_api_set_view(SCREEN_VIEW_FLASH, flash_monitor_api_get_board_name());
        case WHEEL_FSM_STATE_IDLE:
            // The main page follows the ECU: AS page during an autonomous mission (TODO(#12): Figma "Mission - EBS TEST").
            return (ui_data_api_get()->autonomous != 0U) ? screen_api_set_view(SCREEN_VIEW_PLACEHOLDER, "AUTONOMOUS") : screen_api_set_view(SCREEN_VIEW_DRIVER, NULL);
        case WHEEL_FSM_STATE_ERROR:
        case WHEEL_FSM_STATE_COUNT:
        default:
            return screen_api_set_view(SCREEN_VIEW_DRIVER, NULL);
    }
}

EAGLETRT_STATIC void prv_scheduler_api_task_render(uint32_t tick_ms) {
    EAGLETRT_API_UNUSED(tick_ms);
    // An ERROR leaves the last frame on screen.
    const enum WheelFsmState state = wheel_fsm_api_get_state();
    if (state == WHEEL_FSM_STATE_ERROR) {
        return;
    }

    if (prv_scheduler_api_show_mode(state) != SCREEN_RC_OK) {
        EAGLETRT_API_UNUSED(wheel_fsm_api_request(WHEEL_FSM_STATE_ERROR));
        return;
    }

    // Setters are no-ops when nothing changed, so syncing every frame is cheap.
    if (screen_api_sync_data(ui_data_api_get()) != SCREEN_RC_OK) {
        EAGLETRT_API_UNUSED(wheel_fsm_api_request(WHEEL_FSM_STATE_ERROR));
        return;
    }

    // Asynchronous drawing: the last frame isn't on screen yet. Drawing now
    // would land in the buffer that frame is still using, and each render
    // must be followed by exactly one swap (the screen's back-buffer
    // catch-up relies on it). Its changes stay pending for the next render.
    if (scheduler_handler.config.render_busy != NULL) {
        if (scheduler_handler.config.render_busy()) {
            if (!timeout_api_is_running(scheduler_handler.render_stall_timeout)) {
                EAGLETRT_API_UNUSED(timeout_api_start(scheduler_handler.render_stall_timeout));
            }
            return;
        }
        EAGLETRT_API_UNUSED(timeout_api_stop(scheduler_handler.render_stall_timeout));
    }

    switch (screen_api_update()) {
        case SCREEN_RC_OK:
            break;
        case SCREEN_RC_RENDERED:
            scheduler_handler.config.swap_framebuffers();
            scheduler_handler.frames_in_window++;
            break;
        case SCREEN_RC_ERROR:
        case SCREEN_RC_NULL_POINTER:
        default:
            EAGLETRT_API_UNUSED(wheel_fsm_api_request(WHEEL_FSM_STATE_ERROR));
            break;
    }
}

/*!
 * \brief Close the statistics window into the health snapshot of the WHEEL debug page.
 *
 * \param tick_ms Current tick.
 * \param dropped_in_window libtimebase runs dropped in the window.
 */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
EAGLETRT_STATIC void prv_scheduler_api_update_health(uint32_t tick_ms, uint16_t dropped_in_window) {
    struct WheelHealth *health = &ui_data_api_get()->wheel;
    health->window_ms = tick_ms - scheduler_handler.window_start_ms;
    health->frames = scheduler_handler.frames_in_window;
    health->render_max_us = scheduler_handler.stats[SCHEDULER_TASK_RENDER].window_max_us;
    health->inputs_max_us = scheduler_handler.stats[SCHEDULER_TASK_INPUTS].window_max_us;
    health->dropped_runs = dropped_in_window;
    health->uptime_s = tick_ms / 1000U;
    scheduler_handler.window_start_ms = tick_ms;
    scheduler_handler.frames_in_window = 0U;
    if (scheduler_handler.config.read_health != NULL) {
        scheduler_handler.config.read_health(health);
    }
}

EAGLETRT_STATIC void prv_scheduler_api_task_windows(uint32_t tick_ms) {
    EAGLETRT_API_UNUSED(tick_ms);
    ui_data_api_rotate_windows();
}

EAGLETRT_STATIC void prv_scheduler_api_task_stats(uint32_t tick_ms) {
    // Executions libtimebase skipped in this window because a task was late by
    // more than its period. libtimebase's counter is cumulative and saturates
    // at UINT16_MAX, after that the delta reads 0.
    const uint16_t dropped = tasks_api_get_dropped_task_executions(&scheduler_handler.tasks);
    const uint16_t dropped_in_window = (uint16_t)(dropped - scheduler_handler.dropped_at_last_log);
    scheduler_handler.dropped_at_last_log = dropped;
    prv_scheduler_api_update_health(tick_ms, dropped_in_window);

    if (scheduler_handler.config.get_cycles == NULL) {
        return;
    }

    // Two short lines: the logger truncates long records. The UART write is
    // blocking, so this task itself shows up as the slow one in the stats.
    struct SchedulerTaskStats *stats = scheduler_handler.stats;
    EAGLETRT_API_UNUSED(logger_api_log(LOGGER_LEVEL_INFO, "tasks 0-4 max us %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32, stats[0].window_max_us, stats[1].window_max_us, stats[2].window_max_us, stats[3].window_max_us, stats[4].window_max_us));
    EAGLETRT_API_UNUSED(logger_api_log(LOGGER_LEVEL_INFO, "tasks 5-9 max us %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32 " %" PRIu32, stats[5].window_max_us, stats[6].window_max_us, stats[7].window_max_us, stats[8].window_max_us, stats[9].window_max_us));
    EAGLETRT_API_UNUSED(logger_api_log(LOGGER_LEVEL_INFO, "tasks dropped runs %" PRIu16 " (total %" PRIu16 ")", dropped_in_window, dropped));

    for (uint8_t i = 0U; i < SCHEDULER_TASK_COUNT; i++) {
        stats[i].window_max_us = 0U;
    }

    if (scheduler_handler.config.report_stats != NULL) {
        scheduler_handler.config.report_stats();
    }
}

/*!
 * \brief Input router hook: a request action fired.
 *
 * \details MENU (the combo) opens the menu from IDLE, DEBUG and the screen
 *     saver. MOVE, SELECT and BACK drive the menu; BACK from CALIBRATION goes
 *     back to it.
 *
 * \param request What is asked.
 * \param amount MOVE: rows to move.
 */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
EAGLETRT_STATIC void prv_scheduler_api_on_request(enum InputRequest request, int8_t amount) {
    // The bindings decide which state each request can come from (input-router-api.c).
    if (request == INPUT_REQUEST_MENU) {
        if (wheel_fsm_api_request(WHEEL_FSM_STATE_MENU) == WHEEL_FSM_RC_OK) {
            screen_api_menu_open();
        }
        return;
    }
    if (request == INPUT_REQUEST_TAB) {
        // Bound in DEBUG only.
        if (screen_api_debug_step(amount) != SCREEN_RC_OK) {
            EAGLETRT_API_UNUSED(wheel_fsm_api_request(WHEEL_FSM_STATE_ERROR));
        }
        return;
    }
    if (wheel_fsm_api_get_state() != WHEEL_FSM_STATE_MENU) {
        // CALIBRATION: BACK keeps the menu cursor where it was.
        EAGLETRT_API_UNUSED(wheel_fsm_api_request(WHEEL_FSM_STATE_MENU));
        return;
    }

    const enum MenuInput input = (request == INPUT_REQUEST_MOVE) ? MENU_INPUT_MOVE : ((request == INPUT_REQUEST_SELECT) ? MENU_INPUT_SELECT : MENU_INPUT_BACK);
    switch (screen_api_menu_handle(input, amount)) {
        case MENU_ACTION_EXIT:
            EAGLETRT_API_UNUSED(wheel_fsm_api_request(WHEEL_FSM_STATE_IDLE));
            break;
        case MENU_ACTION_CALIBRATIONS:
            EAGLETRT_API_UNUSED(wheel_fsm_api_request(WHEEL_FSM_STATE_CALIBRATION));
            break;
        case MENU_ACTION_SCREEN_SAVER:
            EAGLETRT_API_UNUSED(wheel_fsm_api_request(WHEEL_FSM_STATE_SCREEN_SAVER));
            break;
        case MENU_ACTION_DEBUG:
            EAGLETRT_API_UNUSED(wheel_fsm_api_request(WHEEL_FSM_STATE_DEBUG));
            break;
        case MENU_ACTION_NONE:
        default:
            break;
    }
}

/*!
 * \brief Tasks silenced while another board is being flashed.
 *
 * \details Every CAN producer except the FSM status (which must report FLASH),
 *     and the inputs: a knob turned meanwhile would go on the bus right away
 *     through the parameters on-change hook. RX, the TX flush and the render
 *     keep running.
 */
EAGLETRT_STATIC const enum SchedulerTaskId prv_scheduler_api_flash_muted_tasks[] = {
    SCHEDULER_TASK_INPUTS,
    SCHEDULER_TASK_CAN_CONTROL_MAPS,
    SCHEDULER_TASK_CAN_BUTTON_STATUS,
    SCHEDULER_TASK_CAN_VERSION,
};

#define SCHEDULER_FLASH_MUTED_TASK_COUNT (sizeof(prv_scheduler_api_flash_muted_tasks) / sizeof(prv_scheduler_api_flash_muted_tasks[0]))

/*!
 * \brief FSM hook, IDLE -> FLASH: pause the muted tasks.
 */
EAGLETRT_STATIC void prv_scheduler_api_enter_flash(void) {
    for (size_t i = 0U; i < SCHEDULER_FLASH_MUTED_TASK_COUNT; i++) {
        EAGLETRT_API_UNUSED(scheduler_api_pause_task(prv_scheduler_api_flash_muted_tasks[i]));
    }
}

/*!
 * \brief FSM hook, FLASH -> IDLE: resume the muted tasks.
 */
EAGLETRT_STATIC void prv_scheduler_api_leave_flash(void) {
    for (size_t i = 0U; i < SCHEDULER_FLASH_MUTED_TASK_COUNT; i++) {
        EAGLETRT_API_UNUSED(scheduler_api_resume_task(prv_scheduler_api_flash_muted_tasks[i]));
    }
}

/*!
 * \brief Period, start offset and body of every task, indexed by SchedulerTaskId.
 *
 * \details Cyclic CAN messages use their libcan cycle time.
 *
 *     Start offsets stagger the tasks so the slow ones don't pile up in the
 *     same routine call. Measured on hardware (idle): every task is at the µs
 *     level except STATS (~10 ms of blocking UART) and RENDER (~17 ms when redrawing full dashboard),
 *     so RENDER is shifted by half the INPUTS period and STATS
 *     away from both: with 10/20 ms periods they never meet. Staggering the
 *     µs-level CAN tasks buys nothing measurable, they keep starting at 0.
 */
EAGLETRT_STATIC const struct SchedulerTask prv_scheduler_api_tasks[SCHEDULER_TASK_COUNT] = {
    [SCHEDULER_TASK_CAN_RX] = { 1U, 0U, prv_scheduler_api_task_can_rx },
    [SCHEDULER_TASK_INPUTS] = { 10U, 0U, prv_scheduler_api_task_inputs },
    [SCHEDULER_TASK_FSM] = { 5U, 0U, prv_scheduler_api_task_fsm },
    [SCHEDULER_TASK_CAN_CONTROL_MAPS] = { (uint16_t)can_primary_cycle_time_controlmapsset, 0U, prv_scheduler_api_task_can_control_maps },
    [SCHEDULER_TASK_CAN_BUTTON_STATUS] = { (uint16_t)can_primary_cycle_time_steeringwheelbuttonstatus, 0U, prv_scheduler_api_task_can_button_status },
    [SCHEDULER_TASK_CAN_FSM_STATUS] = { (uint16_t)can_primary_cycle_time_steeringwheelfsm, 0U, prv_scheduler_api_task_can_fsm_status },
    [SCHEDULER_TASK_CAN_VERSION] = { (uint16_t)can_primary_cycle_time_steeringwheelversion, 0U, prv_scheduler_api_task_can_version },
    [SCHEDULER_TASK_CAN_TX] = { 1U, 0U, prv_scheduler_api_task_can_tx },
    [SCHEDULER_TASK_RENDER] = { 20U, 5U, prv_scheduler_api_task_render },
    [SCHEDULER_TASK_STATS] = { SCHEDULER_STATS_LOG_PERIOD_MS, 3U, prv_scheduler_api_task_stats },
    [SCHEDULER_TASK_WINDOWS] = { 1000U, 7U, prv_scheduler_api_task_windows },
};

/*!
 * \brief Tick getter handed to libtimebase.
 *
 * \details libtimebase reads the time by itself (once per routine, and on
 *     every API call). Caching the value here gives the tasks, and anyone
 *     calling scheduler_api_get_tick, exactly the tick the scheduler acted on:
 *     mixing it with a fresher read of the hardware clock makes "now" older
 *     than an event stamped during the same routine.
 *
 * \return The current tick, in milliseconds.
 */
EAGLETRT_STATIC uint32_t prv_scheduler_api_read_tick(void) {
    if (scheduler_handler.config.get_tick == NULL) {
        EAGLETRT_API_UNUSED(wheel_fsm_api_request(WHEEL_FSM_STATE_ERROR));
        return 0U;
    }
    scheduler_handler.tick = scheduler_handler.config.get_tick();
    return scheduler_handler.tick;
}

/*!
 * \brief Single libtimebase callback: runs a task body and times it.
 *
 * \param task_id The task being executed.
 */
EAGLETRT_STATIC void prv_scheduler_api_run_task(uint8_t task_id) {
    if (task_id >= SCHEDULER_TASK_COUNT) {
        return;
    }

    const scheduler_get_cycles_callback get_cycles = scheduler_handler.config.get_cycles;
    const uint32_t start = (get_cycles != NULL) ? get_cycles() : 0U;

    prv_scheduler_api_tasks[task_id].function(scheduler_handler.tick);

    if (get_cycles == NULL) {
        return;
    }

    // Unsigned subtraction survives the counter wrapping once.
    const uint32_t elapsed_us = (get_cycles() - start) / scheduler_handler.config.cycles_per_us;
    struct SchedulerTaskStats *stats = &scheduler_handler.stats[task_id];
    stats->runs++;
    stats->last_us = elapsed_us;
    stats->max_us = EAGLETRT_API_MAX(stats->max_us, elapsed_us);
    stats->window_max_us = EAGLETRT_API_MAX(stats->window_max_us, elapsed_us);
}

/*!
 * \brief A frame stayed in flight too long: same as any other screen failure.
 *
 * \details The last complete frame stays on screen and the bus reports ERROR.
 *
 * \param context Unused.
 */
EAGLETRT_STATIC void prv_scheduler_api_on_render_stall(void *context) {
    EAGLETRT_API_UNUSED(context);
    EAGLETRT_API_UNUSED(logger_api_log(LOGGER_LEVEL_ERROR, "Frame stuck in flight"));
    EAGLETRT_API_UNUSED(wheel_fsm_api_request(WHEEL_FSM_STATE_ERROR));
}

enum SchedulerReturnCode scheduler_api_init(const struct SchedulerConfig *config) {
    if (config == NULL ||
        config->get_tick == NULL ||
        config->poll_inputs == NULL ||
        config->swap_framebuffers == NULL ||
        config->reset == NULL ||
        (config->get_cycles != NULL && config->cycles_per_us == 0U)) {
        return SCHEDULER_RC_NULL_POINTER;
    }

    memset(&scheduler_handler, 0, sizeof(scheduler_handler));
    scheduler_handler.config = *config;
    scheduler_handler.config.post.parameters_on_change = prv_scheduler_api_on_parameter_change;

    // The timeout pool comes first: the flash monitor and the input events
    // take their timeouts from it, and the POST (FSM INIT step below) wires
    // the inputs to the event layer.
    if (timeout_api_init(prv_scheduler_api_read_tick) != TIMEOUT_RC_OK) {
        return SCHEDULER_RC_ERROR;
    }
    if (timeout_api_create(SCHEDULER_RENDER_STALL_TIMEOUT_MS, prv_scheduler_api_on_render_stall, NULL, &scheduler_handler.render_stall_timeout) != TIMEOUT_RC_OK) {
        return SCHEDULER_RC_ERROR;
    }
    if (flash_monitor_api_init(config->reset) != FLASH_MONITOR_RC_OK || can_communications_router_api_init() != CAN_COMMUNICATION_RC_OK) {
        return SCHEDULER_RC_ERROR;
    }
    const struct InputRouterConfig router_config = {
        .get_state = wheel_fsm_api_get_state,
        .on_request = prv_scheduler_api_on_request,
    };
    if (input_events_api_init(input_router_api_handle_event, input_router_api_active_combos) != INPUT_EVENTS_RC_OK ||
        input_router_api_init(&router_config) != INPUT_ROUTER_RC_OK) {
        return SCHEDULER_RC_ERROR;
    }

    const struct WheelFsmConfig fsm_config = {
        .post = &scheduler_handler.config.post,
        .enter_flash = prv_scheduler_api_enter_flash,
        .leave_flash = prv_scheduler_api_leave_flash,
        .mission_known = prv_scheduler_api_mission_known,
    };
    if (wheel_fsm_api_init(&fsm_config) != WHEEL_FSM_RC_OK) {
        return SCHEDULER_RC_ERROR;
    }
    // POST runs once, before any task: a failure leaves the FSM in ERROR
    // and the tasks still report it on the bus. The first step runs INIT,
    // the transition it requests is applied at the end of the same step.
    if (wheel_fsm_api_run_state() != WHEEL_FSM_RC_OK) {
        return SCHEDULER_RC_ERROR;
    }

    TaskList task_list = { 0 };
    for (uint8_t i = 0U; i < SCHEDULER_TASK_COUNT; i++) {
        task_list[i] = (struct Task){
            .task_id = i,
            .state = TASKS_STATE_ENABLED,
            .repeats = 0U,
            .function = prv_scheduler_api_run_task,
            .interval = prv_scheduler_api_tasks[i].interval_ms,
            .start = prv_scheduler_api_tasks[i].start_ms,
        };
    }

    if (tasks_api_init(&scheduler_handler.tasks, task_list, SCHEDULER_TASK_COUNT, prv_scheduler_api_read_tick) != TASKS_RC_OK) {
        return SCHEDULER_RC_ERROR;
    }
    return SCHEDULER_RC_OK;
}

enum SchedulerReturnCode scheduler_api_routine(void) {
    if (scheduler_handler.config.get_tick == NULL) {
        return SCHEDULER_RC_NULL_POINTER;
    }

    enum SchedulerReturnCode return_code = SCHEDULER_RC_OK;
    if (tasks_api_routine(&scheduler_handler.tasks) != TASKS_RC_OK) {
        return_code = SCHEDULER_RC_ERROR;
    }
    if (timeout_api_routine() != TIMEOUT_RC_OK) {
        return_code = SCHEDULER_RC_ERROR;
    }
    return return_code;
}

enum WheelFsmState scheduler_api_get_fsm_state(void) {
    return wheel_fsm_api_get_state();
}

enum SchedulerReturnCode scheduler_api_pause_task(enum SchedulerTaskId task_id) {
    if (task_id >= SCHEDULER_TASK_COUNT) {
        return SCHEDULER_RC_ERROR;
    }
    return (tasks_api_pause_task(&scheduler_handler.tasks, task_id) == TASKS_RC_OK) ? SCHEDULER_RC_OK : SCHEDULER_RC_ERROR;
}

enum SchedulerReturnCode scheduler_api_resume_task(enum SchedulerTaskId task_id) {
    if (task_id >= SCHEDULER_TASK_COUNT) {
        return SCHEDULER_RC_ERROR;
    }
    // ENABLED from PAUSED keeps the time that was left until the next run.
    return (tasks_api_enable_task(&scheduler_handler.tasks, task_id) == TASKS_RC_OK) ? SCHEDULER_RC_OK : SCHEDULER_RC_ERROR;
}

uint32_t scheduler_api_get_tick(void) {
    return scheduler_handler.tick;
}
