/*!
 * \file can-placeholders.h
 * \date 2026-11-19
 * \authors Alessandro Bridi [ale.bridi15@gmail.com]
 * \ingroup Core
 *
 * \brief Messages the pages need that libcan does not define yet (D16, §5.7).
 *
 * \details Their UIDataSource exists and their page fields are wired, so
 *     the pages show "--" until the message arrives. When libcan adds one:
 *     put its frame ID in the router's source table, decode it in
 *     can_communications_router_api_receive_primary, add it to the FDCAN
 *     filters, and delete its line here. Search for TODO(libcan).
 *
 *     Still missing in libcan 20.1.0 (2026-12-01):
 *     - Calibration: commands (zero / min / max per sensor) from the wheel to
 *       the boards owning the sensors (pedals, steering, DAS front / rear),
 *       their acks and live readings. Nothing exists yet (#14).
 *     - Tyre temperature (TyreTemperatureFront/Rear were removed) and tyre
 *       pressure; disc temperature (per wheel).
 *     - Cooling tanks: temperature and level, left and right.
 *     - GPS: latitude, longitude, speed.
 *     - AS computer: status and version (the SW tab's PC AS row stays OFFLINE).
 *     - EBS armed state.
 *     - LVAC charge current (CORVI feeds the LVAC charger input).
 *     - Shutdown nodes not read: the four A-arms, the inverter interlocks.
 *     - Suspension travel per corner (SuspensionFront/Rear were removed).
 *     - LV state reason (LvacErrors has 16 unnamed bits: meaning unknown).
 *     - A mission page to request a mission (#11): SteeringWheelFsm.mission
 *       echoes the ECU's mission until then.
 */

#ifndef CAN_PLACEHOLDERS_H
#define CAN_PLACEHOLDERS_H

#include <stdint.h>

/*!
 * \brief Frame ID of a source whose message is not in libcan yet: matches no frame.
 */
#define CAN_PLACEHOLDER_MESSAGE_ID (UINT32_MAX)

#endif // CAN_PLACEHOLDERS_H
