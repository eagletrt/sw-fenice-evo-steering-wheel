/*!
 * \file test-can-router.c
 * \date 2026-11-02
 * \authors Alessandro Bridi [ale.bridi15@gmail.com]
 *
 * \brief Unit tests for the CAN router's receive path and FDCAN filter list.
 *
 * \details Frames go through the real flash monitor, on the real timeout
 *     pool with a fake clock; the reset is a fake.
 */

#include "unity.h"
#include "fff.h"
#include "can/router/can-communications-router-api.h"
#include "can-primary-api.h"
#include "can/flash-monitor/flash-monitor-api.h"
#include "inputs/parameters/parameters-api.h"
#include "ui/data/ui-data-api.h"
#include "util/timeout/timeout-api.h"
#include <string.h>

DEFINE_FFF_GLOBALS;

FAKE_VOID_FUNC(fake_reset);

/* Every <Board>FlashingTx/Rx pair libcan defines, the wheel's own and the spare included. */
#define TEST_ROUTER_FLASH_FIRST_ID ((uint32_t)CAN_PRIMARY_MESSAGE_FRAME_ID_ECUFLASHINGTX)
#define TEST_ROUTER_FLASH_LAST_ID ((uint32_t)CAN_PRIMARY_MESSAGE_FRAME_ID_STEERINGBOARDFLASHINGRX)
#define TEST_ROUTER_FLASH_PAIRS (17U)

/* Messages the dashboard decodes. */
static const uint32_t prv_dashboard_ids[] = {
    CAN_PRIMARY_MESSAGE_FRAME_ID_ECUFSM,
    CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDESTIMATEDSOC,
    CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDTEMPERATUREINFO,
    CAN_PRIMARY_MESSAGE_FRAME_ID_INVERTERTEMPERATURE,
    CAN_PRIMARY_MESSAGE_FRAME_ID_MOTORTEMPERATURE,
    CAN_PRIMARY_MESSAGE_FRAME_ID_SECTORINFO,
    CAN_PRIMARY_MESSAGE_FRAME_ID_CONTROLMAPS,
    CAN_PRIMARY_MESSAGE_FRAME_ID_LVACESTIMATEDSOC,
    CAN_PRIMARY_MESSAGE_FRAME_ID_ESTIMATEDVEHICLEVELOCITY,
    CAN_PRIMARY_MESSAGE_FRAME_ID_PEDALSTHROTTLE,
    CAN_PRIMARY_MESSAGE_FRAME_ID_PEDALSBRAKE,
    CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDFEEDBACKSHUTDOWN,
};

#define TEST_ROUTER_DASHBOARD_COUNT (sizeof(prv_dashboard_ids) / sizeof(prv_dashboard_ids[0]))

static uint32_t prv_now;

static uint32_t prv_get_tick(void) {
    return prv_now;
}

/* Serialize a libcan message and hand it to the router. */
static enum CanCommunicationReturnCode prv_receive(enum CanPrimaryMessageFrameId id, union CanPrimaryMessage *message) {
    struct CanCommunicationFrame frame = { .id = (uint32_t)id, .length = 8U };
    TEST_ASSERT_TRUE(can_primary_api_serialize_from_id(id, message, frame.data) >= 0);
    return can_communications_router_api_receive_primary(&frame);
}

void setUp(void) {
    RESET_FAKE(fake_reset);
    FFF_RESET_HISTORY();
    prv_now = 0U;
    memset(ui_data_api_get(), 0, sizeof(struct UIData));
    ui_data_api_get()->ecu_state = UI_DATA_ECU_UNKNOWN;
    TEST_ASSERT_EQUAL(TIMEOUT_RC_OK, timeout_api_init(prv_get_tick));
    TEST_ASSERT_EQUAL(FLASH_MONITOR_RC_OK, flash_monitor_api_init(fake_reset));
    TEST_ASSERT_EQUAL(CAN_COMMUNICATION_RC_OK, can_communications_router_api_init());
}

static void prv_receive_ecu(enum CanPrimaryKrakenStatus kraken_status, enum CanPrimaryAsMissions mission) {
    union CanPrimaryMessage message = { 0 };
    message.ecufsm.kraken_status = kraken_status;
    message.ecufsm.mission = mission;
    message.ecufsm.as_status = CAN_PRIMARY_AS_STATUS_AS_READY;
    TEST_ASSERT_EQUAL(CAN_COMMUNICATION_RC_OK, prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_ECUFSM, &message));
}

void tearDown(void) {
}

/*!
 * \defgroup can_router_receive Tests for can_communications_router_api_receive_primary
 * \{
 */

void test_can_router_rejects_null_frame(void) {
    TEST_ASSERT_EQUAL(CAN_COMMUNICATION_RC_NULL_POINTER, can_communications_router_api_receive_primary(NULL));
}

void test_can_router_decodes_dashboard_messages(void) {
    union CanPrimaryMessage message = { 0 };
    message.sectorinfo = (struct CanPrimarySectorinfo){ .count = 10U, .index = 3U, .lap = 7U, .status = CAN_PRIMARY_SECTOR_STATUS_FAST, .delta_best_lap = -0.42F };

    TEST_ASSERT_EQUAL(CAN_COMMUNICATION_RC_OK, prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_SECTORINFO, &message));

    TEST_ASSERT_EQUAL_UINT(7U, ui_data_api_get()->lap_current);
    TEST_ASSERT_INT32_WITHIN(1, -420, ui_data_api_get()->lap_delta_ms);
    TEST_ASSERT_EQUAL_UINT8(10U, ui_data_api_get()->sector_count);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(CAN_PRIMARY_SECTOR_STATUS_FAST, ui_data_api_get()->sector_status[2], "index is 1-based");
    TEST_ASSERT_EQUAL_UINT8(CAN_PRIMARY_SECTOR_STATUS_INVALID, ui_data_api_get()->sector_status[1]);
    TEST_ASSERT_FALSE(flash_monitor_api_is_active());
}

void test_can_router_a_new_lap_shows_its_time_for_2_s_and_clears_the_sectors(void) {
    union CanPrimaryMessage message = { 0 };
    message.sectorinfo = (struct CanPrimarySectorinfo){ .count = 4U, .index = 4U, .lap = 3U, .status = CAN_PRIMARY_SECTOR_STATUS_BEST, .time = 75.0F };
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_SECTORINFO, &message);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0U, ui_data_api_get()->last_lap_shown, "The first frame is not the end of a lap");

    message.sectorinfo = (struct CanPrimarySectorinfo){ .count = 4U, .index = 1U, .lap = 4U, .status = CAN_PRIMARY_SECTOR_STATUS_SLOW, .time = 81.234F };
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_SECTORINFO, &message);
    TEST_ASSERT_EQUAL_UINT8(1U, ui_data_api_get()->last_lap_shown);
    TEST_ASSERT_UINT32_WITHIN(1U, 81234U, ui_data_api_get()->last_lap_ms);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(CAN_PRIMARY_SECTOR_STATUS_INVALID, ui_data_api_get()->sector_status[3], "New lap: the old sectors are cleared");
    TEST_ASSERT_EQUAL_UINT8(CAN_PRIMARY_SECTOR_STATUS_SLOW, ui_data_api_get()->sector_status[0]);

    prv_now = 1999U;
    TEST_ASSERT_EQUAL(TIMEOUT_RC_OK, timeout_api_routine());
    TEST_ASSERT_EQUAL_UINT8(1U, ui_data_api_get()->last_lap_shown);
    prv_now = 2000U;
    TEST_ASSERT_EQUAL(TIMEOUT_RC_OK, timeout_api_routine());
    TEST_ASSERT_EQUAL_UINT8(0U, ui_data_api_get()->last_lap_shown);
}

void test_can_router_hands_flashing_traffic_to_the_monitor(void) {
    union CanPrimaryMessage message = { 0 };

    TEST_ASSERT_EQUAL(CAN_COMMUNICATION_RC_OK, prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_DASREARFLASHINGRX, &message));

    TEST_ASSERT_TRUE(flash_monitor_api_is_active());
    TEST_ASSERT_EQUAL_STRING("DAS REAR", flash_monitor_api_get_board_name());
    TEST_ASSERT_EQUAL(0, fake_reset_fake.call_count);
}

void test_can_router_own_flashing_frame_resets(void) {
    union CanPrimaryMessage message = { 0 };

    TEST_ASSERT_EQUAL(CAN_COMMUNICATION_RC_OK, prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_STEERINGWHEELFLASHINGRX, &message));

    TEST_ASSERT_EQUAL(1, fake_reset_fake.call_count);
    TEST_ASSERT_FALSE(flash_monitor_api_is_active());
}

void test_can_router_other_libcan_messages_change_nothing(void) {
    union CanPrimaryMessage message = { 0 };

    TEST_ASSERT_EQUAL(CAN_COMMUNICATION_RC_OK, prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_STEERINGWHEELFSM, &message));

    TEST_ASSERT_FALSE(flash_monitor_api_is_active());
    TEST_ASSERT_EQUAL(0, fake_reset_fake.call_count);
}

void test_can_router_unknown_identifier_is_an_error(void) {
    // Not a libcan message: the FDCAN filter should have dropped it.
    const struct CanCommunicationFrame frame = { .id = 0x7FFU, .length = 8U };

    TEST_ASSERT_EQUAL(CAN_COMMUNICATION_RC_RECEIVE_HANDLER_ERROR, can_communications_router_api_receive_primary(&frame));
}

/*! \} */

/*!
 * \defgroup can_router_filters Tests for the FDCAN filter list
 * \{
 */

void test_can_router_primary_filter_count_matches_the_ioc_constant(void) {
    size_t count = 0U;
    TEST_ASSERT_NOT_NULL(can_communications_router_api_get_filters(CAN_COMMUNICATION_NETWORK_PRIMARY, &count));
    TEST_ASSERT_EQUAL_UINT(CAN_COMMUNICATIONS_ROUTER_PRIMARY_FILTER_COUNT, count);
}

void test_can_router_primary_filters_are_valid_ranges(void) {
    size_t count = 0U;
    const struct CanCommunicationsRouterFilter *filters = can_communications_router_api_get_filters(CAN_COMMUNICATION_NETWORK_PRIMARY, &count);
    for (size_t i = 0U; i < count; i++) {
        TEST_ASSERT_TRUE(filters[i].first_id <= filters[i].last_id);
        TEST_ASSERT_TRUE_MESSAGE(filters[i].last_id < (1U << 11U), "Standard identifiers only");
    }
}

void test_can_router_flashing_traffic_is_the_first_filter(void) {
    // If the .ioc has too few slots, the first ones still let the wheel be reflashed.
    size_t count = 0U;
    const struct CanCommunicationsRouterFilter *filters = can_communications_router_api_get_filters(CAN_COMMUNICATION_NETWORK_PRIMARY, &count);
    TEST_ASSERT_EQUAL_UINT16(TEST_ROUTER_FLASH_FIRST_ID, filters[0].first_id);
    TEST_ASSERT_EQUAL_UINT16(TEST_ROUTER_FLASH_LAST_ID, filters[0].last_id);
    TEST_ASSERT_EQUAL_UINT(2U * TEST_ROUTER_FLASH_PAIRS, TEST_ROUTER_FLASH_LAST_ID - TEST_ROUTER_FLASH_FIRST_ID + 1U);
}

void test_can_router_accepts_every_flashing_and_dashboard_identifier(void) {
    for (uint32_t id = TEST_ROUTER_FLASH_FIRST_ID; id <= TEST_ROUTER_FLASH_LAST_ID; id++) {
        TEST_ASSERT_TRUE(can_communications_router_api_accepts(CAN_COMMUNICATION_NETWORK_PRIMARY, id));
    }
    for (size_t i = 0U; i < TEST_ROUTER_DASHBOARD_COUNT; i++) {
        TEST_ASSERT_TRUE(can_communications_router_api_accepts(CAN_COMMUNICATION_NETWORK_PRIMARY, prv_dashboard_ids[i]));
    }
}

void test_can_router_accepts_every_source_and_skips_the_fast_messages(void) {
    // Every message a page decodes gets through (sources with a frame ID).
    TEST_ASSERT_TRUE(can_communications_router_api_accepts(CAN_COMMUNICATION_NETWORK_PRIMARY, CAN_PRIMARY_MESSAGE_FRAME_ID_ECUFSM));
    static const uint32_t ids[] = { CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDVOLTAGEINFO, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDFEEDBACK, CAN_PRIMARY_MESSAGE_FRAME_ID_ECUTORQUEREQUESTED, CAN_PRIMARY_MESSAGE_FRAME_ID_MOTORTORQUEREADINGS, CAN_PRIMARY_MESSAGE_FRAME_ID_MOTORSPEED, CAN_PRIMARY_MESSAGE_FRAME_ID_INVERTERTELEMETRY, CAN_PRIMARY_MESSAGE_FRAME_ID_BRAKEBIAS, CAN_PRIMARY_MESSAGE_FRAME_ID_PEDALSTHROTTLEVOLTAGES, CAN_PRIMARY_MESSAGE_FRAME_ID_PIPOFUSES, CAN_PRIMARY_MESSAGE_FRAME_ID_PIPOPOWERSUPPLY, CAN_PRIMARY_MESSAGE_FRAME_ID_SHUTDOWNECU, CAN_PRIMARY_MESSAGE_FRAME_ID_COOLINGOUT, CAN_PRIMARY_MESSAGE_FRAME_ID_PIPOSHUTDOWN, CAN_PRIMARY_MESSAGE_FRAME_ID_BRAKESEBS, CAN_PRIMARY_MESSAGE_FRAME_ID_IMUACCELERATION, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDCOOLINGTEMPERATURE2, CAN_PRIMARY_MESSAGE_FRAME_ID_ECULIBCANVERSION, CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDVERSIONINFO };
    for (size_t i = 0U; i < sizeof(ids) / sizeof(ids[0]); i++) {
        TEST_ASSERT_TRUE(can_communications_router_api_accepts(CAN_COMMUNICATION_NETWORK_PRIMARY, ids[i]));
    }
    // Fast messages nobody shows stay out of the CPU.
    TEST_ASSERT_FALSE(can_communications_router_api_accepts(CAN_COMMUNICATION_NETWORK_PRIMARY, CAN_PRIMARY_MESSAGE_FRAME_ID_CURVILINEARCOORDINATES));
    TEST_ASSERT_FALSE(can_communications_router_api_accepts(CAN_COMMUNICATION_NETWORK_PRIMARY, CAN_PRIMARY_MESSAGE_FRAME_ID_STEERINGENCODER));
}

void test_can_router_secondary_accepts_nothing(void) {
    size_t count = 1U;
    TEST_ASSERT_NULL(can_communications_router_api_get_filters(CAN_COMMUNICATION_NETWORK_SECONDARY, &count));
    TEST_ASSERT_EQUAL_UINT(0U, count);
    TEST_ASSERT_FALSE(can_communications_router_api_accepts(CAN_COMMUNICATION_NETWORK_SECONDARY, CAN_PRIMARY_MESSAGE_FRAME_ID_ECUFSM));
}

void test_can_router_get_filters_rejects_null_count(void) {
    TEST_ASSERT_NULL(can_communications_router_api_get_filters(CAN_COMMUNICATION_NETWORK_PRIMARY, NULL));
}

/*! \} */

void test_can_router_autonomous_follows_the_mission(void) {
    prv_receive_ecu(CAN_PRIMARY_KRAKEN_STATUS_IDLE, CAN_PRIMARY_AS_MISSIONS_MANUAL);
    TEST_ASSERT_EQUAL_UINT8(1U, ui_data_api_get()->mission_known);
    TEST_ASSERT_EQUAL_UINT8(0U, ui_data_api_get()->autonomous);
    TEST_ASSERT_EQUAL_UINT8(CAN_PRIMARY_KRAKEN_STATUS_IDLE, ui_data_api_get()->ecu_state);
    TEST_ASSERT_EQUAL_UINT8(CAN_PRIMARY_AS_STATUS_AS_READY, ui_data_api_get()->as_status);

    for (uint8_t mission = CAN_PRIMARY_AS_MISSIONS_ACCELERATION; mission <= CAN_PRIMARY_AS_MISSIONS_INSPECTION; mission++) {
        prv_receive_ecu(CAN_PRIMARY_KRAKEN_STATUS_AS_OFF, (enum CanPrimaryAsMissions)mission);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1U, ui_data_api_get()->autonomous, "Any mission but MANUAL: the AS page");
        TEST_ASSERT_EQUAL_UINT8(mission, ui_data_api_get()->mission);
    }
}

void test_can_router_mission_is_unknown_until_the_first_ecufsm(void) {
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0U, ui_data_api_get()->mission_known, "D57: nothing before the ECU has spoken");
    TEST_ASSERT_EQUAL_UINT8(UI_DATA_ECU_UNKNOWN, ui_data_api_get()->ecu_state);
}

void test_can_router_silent_ecu_becomes_unknown_but_keeps_its_mission(void) {
    prv_receive_ecu(CAN_PRIMARY_KRAKEN_STATUS_AS_READY, CAN_PRIMARY_AS_MISSIONS_SKIDPAD);
    prv_now = 3U * (uint32_t)can_primary_cycle_time_ecufsm - 1U;
    TEST_ASSERT_EQUAL(TIMEOUT_RC_OK, timeout_api_routine());
    TEST_ASSERT_EQUAL_UINT8(CAN_PRIMARY_KRAKEN_STATUS_AS_READY, ui_data_api_get()->ecu_state);

    prv_now++;
    TEST_ASSERT_EQUAL(TIMEOUT_RC_OK, timeout_api_routine());
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(UI_DATA_ECU_UNKNOWN, ui_data_api_get()->ecu_state, "Three missed EcuFsm: unknown (A4)");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1U, ui_data_api_get()->autonomous, "The last mission stays: no fall back to manual controls");
    TEST_ASSERT_EQUAL_UINT8(1U, ui_data_api_get()->mission_known);
}

void test_can_router_control_maps_are_shown_and_adopted_once(void) {
    TEST_ASSERT_EQUAL(PARAMETERS_RC_OK, parameters_api_adopt(INPUTS_SHARED_PARAMETER_ID_POWER, 0U));
    union CanPrimaryMessage message = { 0 };
    message.controlmaps = (struct CanPrimaryControlmaps){ .power = 0.7F, .torque_vectoring = 0.2F, .regen = 0.4F, .slip = true };
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_CONTROLMAPS, &message);
    const struct UIData *ui = ui_data_api_get();
    TEST_ASSERT_EQUAL_UINT8(7U, ui->power);
    TEST_ASSERT_EQUAL_UINT8(4U, ui->regen);
    TEST_ASSERT_EQUAL_UINT8(2U, ui->torque);
    TEST_ASSERT_EQUAL_UINT8(1U, ui->slip_on);
    TEST_ASSERT_EQUAL_UINT8(1U, ui->maps_known);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(7U, parameters_api_get(INPUTS_SHARED_PARAMETER_ID_POWER), "The wheel starts from the ECU's maps");
    TEST_ASSERT_EQUAL_UINT8(1U, parameters_api_get(INPUTS_SHARED_PARAMETER_ID_LAUNCH_CONTROL));

    // Later reports are shown but don't move the wheel's own maps (a knob turn may be ahead of them).
    TEST_ASSERT_EQUAL(PARAMETERS_RC_OK, parameters_api_adopt(INPUTS_SHARED_PARAMETER_ID_POWER, 9U));
    message.controlmaps.power = 0.3F;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_CONTROLMAPS, &message);
    TEST_ASSERT_EQUAL_UINT8(3U, ui->power);
    TEST_ASSERT_EQUAL_UINT8(9U, parameters_api_get(INPUTS_SHARED_PARAMETER_ID_POWER));
}

void test_can_router_decodes_the_driver_values(void) {
    union CanPrimaryMessage message = { 0 };
    message.lvacestimatedsoc.soc = 0.82F;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_LVACESTIMATEDSOC, &message);
    memset(&message, 0, sizeof(message));
    message.estimatedvehiclevelocity.u = 24.2F;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_ESTIMATEDVEHICLEVELOCITY, &message);
    memset(&message, 0, sizeof(message));
    message.pedalsthrottle.travel = 0.72F;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_PEDALSTHROTTLE, &message);

    const struct UIData *ui = ui_data_api_get();
    TEST_ASSERT_UINT8_WITHIN(1, 82U, ui->lv_soc);
    TEST_ASSERT_EQUAL_UINT16_MESSAGE(87U, ui->speed_kmh, "24.2 m/s rounded to km/h");
    TEST_ASSERT_UINT8_WITHIN(1, 72U, ui->throttle_percent);
}

void test_can_router_brake_is_the_highest_pressure_one_percent_per_bar(void) {
    union CanPrimaryMessage message = { 0 };
    message.pedalsbrake.pressure_fl = 40.0F;
    message.pedalsbrake.pressure_fr = 40.0F;
    message.pedalsbrake.pressure_rl = 65.4F;
    message.pedalsbrake.pressure_rr = 65.4F;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_PEDALSBRAKE, &message);
    TEST_ASSERT_EQUAL_UINT8(65U, ui_data_api_get()->brake_percent);

    memset(&message, 0, sizeof(message));
    message.pedalsbrake.pressure_fl = 0.9F;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_PEDALSBRAKE, &message);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0U, ui_data_api_get()->brake_percent, "0-1 bar is 0 %");
}

void test_can_router_sd_end_voltage(void) {
    union CanPrimaryMessage message = { 0 };
    message.tsacmainboardfeedbackshutdown.sd_end = 24.0F;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDFEEDBACKSHUTDOWN, &message);
    TEST_ASSERT_FLOAT_WITHIN(0.1F, 24.0F, ui_data_api_get()->shutdown_v[SHUTDOWN_NODE_SD_END]);
    message.tsacmainboardfeedbackshutdown.sd_end = 3.0F;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDFEEDBACKSHUTDOWN, &message);
    TEST_ASSERT_FLOAT_WITHIN(0.1F, 3.0F, ui_data_api_get()->shutdown_v[SHUTDOWN_NODE_SD_END]);
}

void test_can_router_a_frame_makes_its_source_fresh_until_it_goes_silent(void) {
    ui_data_api_get()->stale = UI_DATA_STALE_ALL;
    union CanPrimaryMessage message = { 0 };
    message.pedalsthrottle.travel = 0.5F;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_PEDALSTHROTTLE, &message);
    TEST_ASSERT_TRUE_MESSAGE((UI_DATA_STALE_ALL & ~UI_DATA_STALE_BIT(UI_DATA_SOURCE_THROTTLE)) == ui_data_api_get()->stale, "only the throttle is fresh");

    // 5 ms message: stale after the 500 ms floor, not after 15 ms.
    prv_now = 499U;
    TEST_ASSERT_EQUAL(TIMEOUT_RC_OK, timeout_api_routine());
    TEST_ASSERT_TRUE((ui_data_api_get()->stale & UI_DATA_STALE_BIT(UI_DATA_SOURCE_THROTTLE)) == 0U);
    prv_now = 500U;
    TEST_ASSERT_EQUAL(TIMEOUT_RC_OK, timeout_api_routine());
    TEST_ASSERT_TRUE((ui_data_api_get()->stale & UI_DATA_STALE_BIT(UI_DATA_SOURCE_THROTTLE)) != 0U);
}

void test_can_router_decodes_the_debug_values(void) {
    union CanPrimaryMessage message = { 0 };
    message.tsacmainboardfeedback.airn_close_com = true;
    message.tsacmainboardfeedback.airn_open_mec = 4.5F;
    message.tsacmainboardfeedback.imd_fault_cockpit_led = true;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_TSACMAINBOARDFEEDBACK, &message);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0U, ui_data_api_get()->hv.airp_closed, "Close command clear: AIR+ commanded open");
    TEST_ASSERT_EQUAL_UINT8(1U, ui_data_api_get()->hv.airn_closed);
    TEST_ASSERT_FLOAT_WITHIN(0.05F, 4.5F, ui_data_api_get()->hv.airn_mec_v);
    TEST_ASSERT_EQUAL_UINT8(1U, ui_data_api_get()->hv.imd_fault);

    memset(&message, 0, sizeof(message));
    message.piposhutdown.bspd = 23.5F;
    message.piposhutdown.asms = 20.0F;
    message.piposhutdown.res = 1.0F;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_PIPOSHUTDOWN, &message);
    TEST_ASSERT_FLOAT_WITHIN(0.05F, 23.5F, ui_data_api_get()->shutdown_v[SHUTDOWN_NODE_BSPD]);
    TEST_ASSERT_FLOAT_WITHIN(0.05F, 1.0F, ui_data_api_get()->res_v);

    memset(&message, 0, sizeof(message));
    message.dasshutdown.mushroom_cockpit = 22.0F;
    message.dasshutdown.inertia = 21.0F;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_DASSHUTDOWN, &message);
    TEST_ASSERT_FLOAT_WITHIN(0.1F, 22.0F, ui_data_api_get()->shutdown_v[SHUTDOWN_NODE_COCKPIT_MUSHROOM]);
    TEST_ASSERT_FLOAT_WITHIN(0.1F, 21.0F, ui_data_api_get()->shutdown_v[SHUTDOWN_NODE_INERTIA]);
    TEST_ASSERT_FLOAT_WITHIN(0.1F, 20.0F, ui_data_api_get()->asms_v);

    memset(&message, 0, sizeof(message));
    message.shutdownecu.voltage_out = 23.0F;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_SHUTDOWNECU, &message);
    TEST_ASSERT_FLOAT_WITHIN(0.1F, 23.0F, ui_data_api_get()->shutdown_v[SHUTDOWN_NODE_ECU]);

    memset(&message, 0, sizeof(message));
    message.linecurrenthighpoweras.steering = 0.4F;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_LINECURRENTHIGHPOWERAS, &message);
    TEST_ASSERT_FLOAT_WITHIN(0.05F, 0.4F, ui_data_api_get()->lv.line_a[UI_DATA_PIPO_LINE_STEERING]);

    memset(&message, 0, sizeof(message));
    message.brakesebs.pressure_line2 = 6.0F;
    message.brakesebs.load_line1 = 312U;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_BRAKESEBS, &message);
    TEST_ASSERT_FLOAT_WITHIN(0.1F, 6.0F, ui_data_api_get()->pedals.ebs_line_bar[1]);
    TEST_ASSERT_FLOAT_WITHIN(1.0F, 312.0F, ui_data_api_get()->pedals.ebs_load_n[0]);
    TEST_ASSERT_TRUE_MESSAGE((ui_data_api_get()->stale & UI_DATA_STALE_BIT(UI_DATA_SOURCE_EBS)) == 0U, "BrakesEBS is fresh");
}

void test_can_router_torque_set_point_and_delivered_torque(void) {
    union CanPrimaryMessage message = { 0 };
    message.ecutorquerequested.torque_rl = 24.0F;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_ECUTORQUEREQUESTED, &message);
    TEST_ASSERT_FLOAT_WITHIN(0.1F, 24.0F, ui_data_api_get()->powertrain.torque.rl);
    TEST_ASSERT_EQUAL_HEX16_MESSAGE(0U, ui_data_api_get()->powertrain.torque_window.filled, "The 10 s maximum is of the delivered torque");

    memset(&message, 0, sizeof(message));
    message.motortorquereadings.torque_fr = 18.0F;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_MOTORTORQUEREADINGS, &message);
    TEST_ASSERT_FLOAT_WITHIN(0.1F, 18.0F, ui_data_api_window_max(&ui_data_api_get()->powertrain.torque_window).fr);

    memset(&message, 0, sizeof(message));
    message.motorspeed.speed_rr = 9500;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_MOTORSPEED, &message);
    TEST_ASSERT_FLOAT_WITHIN(1.0F, 9500.0F, ui_data_api_window_max(&ui_data_api_get()->powertrain.rpm_window).rr);
}

void test_can_router_decodes_the_new_powertrain_pedals_and_pipo_messages(void) {
    union CanPrimaryMessage message = { 0 };
    message.invertertelemetry = (struct CanPrimaryInvertertelemetry){ .dc_link = 509.0F, .control_enable = true, .inverter3_status = CAN_PRIMARY_INVERTER_STATUS_CONFIG_ERROR };
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_INVERTERTELEMETRY, &message);
    const struct UIData *ui = ui_data_api_get();
    TEST_ASSERT_FLOAT_WITHIN(0.1F, 509.0F, ui->powertrain.dc_link_v);
    TEST_ASSERT_EQUAL_UINT8(1U, ui->powertrain.control_enable);
    TEST_ASSERT_EQUAL_UINT8(CAN_PRIMARY_INVERTER_STATUS_CONFIG_ERROR, ui->powertrain.inverter_status[2]);

    memset(&message, 0, sizeof(message));
    message.brakebias = (struct CanPrimaryBrakebias){ .measured = 0.56F, .target = 0.58F };
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_BRAKEBIAS, &message);
    TEST_ASSERT_FLOAT_WITHIN(0.6F, 56.0F, ui->pedals.bias);
    TEST_ASSERT_FLOAT_WITHIN(0.6F, 58.0F, ui->pedals.bias_set);

    memset(&message, 0, sizeof(message));
    message.pedalsthrottlevoltages = (struct CanPrimaryPedalsthrottlevoltages){ .apps2 = 2.5F, .pressure_rl = 1.2F };
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_PEDALSTHROTTLEVOLTAGES, &message);
    TEST_ASSERT_FLOAT_WITHIN(0.02F, 2.5F, ui->pedals.apps_v[1]);
    TEST_ASSERT_FLOAT_WITHIN(0.02F, 1.2F, ui->pedals.pressure_v.rl);

    memset(&message, 0, sizeof(message));
    message.pipopowersupply = (struct CanPrimaryPipopowersupply){ .voltage_in_lvac = 24.0F, .voltage_in_corvi = 23.1F, .current = 21.4F, .power = 142.0F };
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_PIPOPOWERSUPPLY, &message);
    TEST_ASSERT_FLOAT_WITHIN(0.05F, 24.0F, ui->lv.input_v);
    TEST_ASSERT_FLOAT_WITHIN(0.05F, 23.1F, ui->lv.corvi_v);

    memset(&message, 0, sizeof(message));
    message.pipofuses = (struct CanPrimaryPipofuses){ .fuse_tlm = true, .fuse_powertrain = true, .fuse_lights = false, .fuse_driver = true, .fuse_shutdown = true, .fuse_cooling_right = true, .fuse_cooling_left = true, .fuse_vision = true, .fuse_pc_as = true, .fuse_steering = true, .fuse_ebs = true };
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_PIPOFUSES, &message);
    TEST_ASSERT_EQUAL_HEX16_MESSAGE(1U << UI_DATA_PIPO_LINE_LIGHTS, ui->lv.fuse_blown, "true = OK: only the lights fuse is blown");
}

void test_can_router_board_versions_and_states(void) {
    union CanPrimaryMessage message = { 0 };
    message.pipolibcanversion = (struct CanPrimaryPipolibcanversion){ .major = 17U, .minor = 2U, .patch = 1U };
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_PIPOLIBCANVERSION, &message);
    message.pipoversioninfo = (struct CanPrimaryPipoversioninfo){ .commit_hash = 0x3d2e9aaU };
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_PIPOVERSIONINFO, &message);
    message.pipofsm.status = CAN_PRIMARY_PIPO_STATUS_FATAL;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_PIPOFSM, &message);
    const struct UIDataBoardInfo *pipo = &ui_data_api_get()->boards[UI_DATA_BOARD_PIPO];
    TEST_ASSERT_EQUAL_UINT16(17U, pipo->libcan[0]);
    TEST_ASSERT_EQUAL_UINT16(1U, pipo->libcan[2]);
    TEST_ASSERT_EQUAL_HEX32(0x3d2e9aaU, pipo->commit);
    TEST_ASSERT_EQUAL_UINT8(UI_DATA_BOARD_KNOWN_COMMIT | UI_DATA_BOARD_KNOWN_LIBCAN, pipo->known);
    TEST_ASSERT_EQUAL_UINT8(CAN_PRIMARY_PIPO_STATUS_FATAL, pipo->status);

    message.telemetryfsm.status = CAN_PRIMARY_TELEMETRY_STATUS_RUN;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_TELEMETRYFSM, &message);
    TEST_ASSERT_EQUAL_UINT8(CAN_PRIMARY_TELEMETRY_STATUS_RUN, ui_data_api_get()->boards[UI_DATA_BOARD_TELEMETRY].status);
    TEST_ASSERT_TRUE((ui_data_api_get()->stale & UI_DATA_STALE_BIT(UI_DATA_SOURCE_TELEMETRY_STATUS)) == 0U);
    message.dasrearversioninfo = (struct CanPrimaryDasrearversioninfo){ .commit_hash = 0x1234567U };
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_DASREARVERSIONINFO, &message);
    TEST_ASSERT_EQUAL_HEX32(0x1234567U, ui_data_api_get()->boards[UI_DATA_BOARD_DAS_REAR].commit);
}

void test_can_router_a_message_without_cycle_time_stays_fresh_for_the_minimum(void) {
    // ImuAcceleration is can_oneshot (-1) in libcan: 3 x -1 used to wrap to an instant timeout.
    ui_data_api_get()->stale = UI_DATA_STALE_ALL;
    union CanPrimaryMessage message = { 0 };
    message.imuacceleration.z = 0.98F;
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_IMUACCELERATION, &message);
    prv_now = 499U;
    TEST_ASSERT_EQUAL(TIMEOUT_RC_OK, timeout_api_routine());
    TEST_ASSERT_TRUE_MESSAGE((ui_data_api_get()->stale & UI_DATA_STALE_BIT(UI_DATA_SOURCE_IMU_ACC)) == 0U, "Fresh for 500 ms");
    prv_now = 500U;
    TEST_ASSERT_EQUAL(TIMEOUT_RC_OK, timeout_api_routine());
    TEST_ASSERT_TRUE((ui_data_api_get()->stale & UI_DATA_STALE_BIT(UI_DATA_SOURCE_IMU_ACC)) != 0U);
}

void test_can_router_heading_is_0_to_360_degrees(void) {
    union CanPrimaryMessage message = { 0 };
    message.estimatedvehicleposition.psi = 1.5707963F; // TODO(libcan): psi says 0..2 pi but 18 bits x 1e-5 stop at 2.62 rad
    prv_receive(CAN_PRIMARY_MESSAGE_FRAME_ID_ESTIMATEDVEHICLEPOSITION, &message);
    TEST_ASSERT_FLOAT_WITHIN(0.5F, 90.0F, ui_data_api_get()->chassis.heading_deg);
}

int main(void) {
    UNITY_BEGIN();

    RUN_TEST(test_can_router_rejects_null_frame);
    RUN_TEST(test_can_router_decodes_dashboard_messages);
    RUN_TEST(test_can_router_a_new_lap_shows_its_time_for_2_s_and_clears_the_sectors);
    RUN_TEST(test_can_router_hands_flashing_traffic_to_the_monitor);
    RUN_TEST(test_can_router_own_flashing_frame_resets);
    RUN_TEST(test_can_router_other_libcan_messages_change_nothing);
    RUN_TEST(test_can_router_unknown_identifier_is_an_error);

    RUN_TEST(test_can_router_primary_filter_count_matches_the_ioc_constant);
    RUN_TEST(test_can_router_primary_filters_are_valid_ranges);
    RUN_TEST(test_can_router_flashing_traffic_is_the_first_filter);
    RUN_TEST(test_can_router_accepts_every_flashing_and_dashboard_identifier);
    RUN_TEST(test_can_router_accepts_every_source_and_skips_the_fast_messages);
    RUN_TEST(test_can_router_secondary_accepts_nothing);
    RUN_TEST(test_can_router_get_filters_rejects_null_count);

    RUN_TEST(test_can_router_autonomous_follows_the_mission);
    RUN_TEST(test_can_router_mission_is_unknown_until_the_first_ecufsm);
    RUN_TEST(test_can_router_silent_ecu_becomes_unknown_but_keeps_its_mission);
    RUN_TEST(test_can_router_control_maps_are_shown_and_adopted_once);

    RUN_TEST(test_can_router_decodes_the_driver_values);
    RUN_TEST(test_can_router_brake_is_the_highest_pressure_one_percent_per_bar);
    RUN_TEST(test_can_router_sd_end_voltage);
    RUN_TEST(test_can_router_a_frame_makes_its_source_fresh_until_it_goes_silent);

    RUN_TEST(test_can_router_decodes_the_debug_values);
    RUN_TEST(test_can_router_torque_set_point_and_delivered_torque);
    RUN_TEST(test_can_router_decodes_the_new_powertrain_pedals_and_pipo_messages);
    RUN_TEST(test_can_router_board_versions_and_states);
    RUN_TEST(test_can_router_a_message_without_cycle_time_stays_fresh_for_the_minimum);
    RUN_TEST(test_can_router_heading_is_0_to_360_degrees);
    return UNITY_END();
}
