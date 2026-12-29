// metric_source_map.cpp — SignalK path -> MetricSource bridge, host-testable.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include "metric_source_map.h"

#include <string.h>

namespace ui::metric_map {

using ui::layouts::MetricSource;

MetricSource path_to_source(const char *p) {
    if (!p || !p[0]) return MetricSource::None;
    if (strcmp(p, "environment.wind.speedApparent") == 0) return MetricSource::AWS_kn;
    if (strcmp(p, "environment.wind.angleApparent") == 0) return MetricSource::AWA_deg;
    if (strcmp(p, "environment.wind.speedTrue") == 0) return MetricSource::TWS_kn;
    if (strcmp(p, "environment.wind.angleTrueWater") == 0) return MetricSource::TWA_deg;
    if (strcmp(p, "navigation.speedOverGround") == 0) return MetricSource::SOG_kn;
    if (strcmp(p, "navigation.speedThroughWater") == 0) return MetricSource::STW_kn;
    if (strcmp(p, "navigation.courseOverGroundTrue") == 0) return MetricSource::COG_deg;
    if (strcmp(p, "navigation.headingTrue") == 0) return MetricSource::HDG_deg;
    if (strcmp(p, "navigation.position") == 0) return MetricSource::Position;
    if (strcmp(p, "environment.depth.belowTransducer") == 0) return MetricSource::Depth_m;
    if (strcmp(p, "environment.depth.belowKeel") == 0) return MetricSource::DepthKeel_m;
    if (strcmp(p, "environment.water.temperature") == 0) return MetricSource::WaterTemp_C;
    if (strcmp(p, "electrical.batteries.house.voltage") == 0) return MetricSource::BatteryV;
    if (strcmp(p, "electrical.batteries.house.stateOfCharge") == 0)
        return MetricSource::BatterySOC_pct;
    if (strcmp(p, "navigation.courseRhumbline.nextPoint.distance") == 0) return MetricSource::DTW;
    if (strcmp(p, "navigation.courseRhumbline.nextPoint.bearingTrue") == 0)
        return MetricSource::BTW_deg;
    if (strcmp(p, "navigation.courseRhumbline.crossTrackError") == 0) return MetricSource::XTE;
    if (strcmp(p, "navigation.courseRhumbline.velocityMadeGood") == 0) return MetricSource::VMG_kn;
    // SignalK 2.x waypoint VMG (course provider); built-in route/steering bind
    // the performance path (midl fix/vmg-waypoint-path).
    if (strcmp(p, "performance.velocityMadeGoodToWaypoint") == 0) return MetricSource::VMG_kn;
    if (strcmp(p, "navigation.course.calcValues.velocityMadeGood") == 0)
        return MetricSource::VMG_kn;
    if (strcmp(p, "performance.velocityMadeGood") == 0) return MetricSource::VMGwind_kn;
    if (strcmp(p, "navigation.courseRhumbline.bearingTrackTrue") == 0) return MetricSource::CTS_deg;
    if (strcmp(p, "steering.rudderAngle") == 0) return MetricSource::Rudder_deg;
    if (strcmp(p, "steering.autopilot.state") == 0) return MetricSource::APState;
    // ---- coverage wave. Instance-bearing paths map only the CANONICAL
    // instance ("house" bank, "main" engine) onto the typed enum — a
    // non-canonical instance falls through to None so the raw path is
    // retained and served by the dynamic PathStore (and the per-screen
    // subscription manager subscribes the actual authored path, not a
    // remapped canonical one). The PARSER still prefix-matches any
    // instance into the typed fields (first/primary engine wins).
    if (strcmp(p, "environment.outside.temperature") == 0) return MetricSource::OutsideTemp_C;
    if (strcmp(p, "environment.outside.pressure") == 0) return MetricSource::OutsidePressure_hPa;
    if (strcmp(p, "environment.outside.humidity") == 0 ||
        strcmp(p, "environment.outside.relativeHumidity") == 0)
        return MetricSource::Humidity_pct;
    // navigation.attitude is a {roll,pitch,yaw} object; the clinometer's
    // primary reading is roll, so the object path bridges to Roll_deg.
    if (strcmp(p, "navigation.attitude") == 0) return MetricSource::Roll_deg;
    if (strcmp(p, "navigation.attitude.roll") == 0) return MetricSource::Roll_deg;
    if (strcmp(p, "navigation.attitude.pitch") == 0) return MetricSource::Pitch_deg;
    if (strcmp(p, "navigation.rateOfTurn") == 0) return MetricSource::ROT_degmin;
    if (strcmp(p, "navigation.trip.log") == 0) return MetricSource::TripLog_nm;
    if (strcmp(p, "navigation.log") == 0) return MetricSource::Log_nm;
    if (strcmp(p, "navigation.headingMagnetic") == 0) return MetricSource::HDGm_deg;
    if (strcmp(p, "navigation.magneticVariation") == 0) return MetricSource::Variation_deg;
    if (strcmp(p, "electrical.batteries.house.current") == 0) return MetricSource::BattCurrent_A;
    if (strcmp(p, "electrical.batteries.house.temperature") == 0) return MetricSource::BattTemp_C;
    if (strcmp(p, "propulsion.main.revolutions") == 0) return MetricSource::EngineRpm;
    if (strcmp(p, "propulsion.main.temperature") == 0) return MetricSource::EngineCoolant_C;
    if (strcmp(p, "propulsion.main.oilPressure") == 0) return MetricSource::EngineOilP_bar;
    if (strcmp(p, "propulsion.main.fuel.rate") == 0) return MetricSource::EngineFuelRate_lph;
    if (strcmp(p, "propulsion.main.runTime") == 0) return MetricSource::EngineHours_h;
    return MetricSource::None;
}

const char *const *alias_paths(MetricSource s) {
    // Waypoint VMG: SignalK 2.x course providers publish it only under these
    // two paths (same value); the canonical courseRhumbline path is the v1 one.
    static const char *const kVmg[] = {"performance.velocityMadeGoodToWaypoint",
                                       "navigation.course.calcValues.velocityMadeGood", nullptr};
    static const char *const kNone[] = {nullptr};
    switch (s) {
    case MetricSource::VMG_kn:
        return kVmg;
    default:
        return kNone;
    }
}

}  // namespace ui::metric_map
