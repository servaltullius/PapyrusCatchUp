#pragma once

#include "VMCatchUp.h"

#include <chrono>
#include <format>
#include <string>

namespace VMCatchUp
{
    inline std::string FormatStatsLine(const Stats& stats)
    {
        if (stats.frames == 0) {
            return {};
        }
        const auto milliseconds = [](std::uint64_t nanoseconds) {
            return std::chrono::duration<double, std::milli>(std::chrono::duration<double, std::nano>(nanoseconds)).count();
        };
        const auto frames = static_cast<double>(stats.frames);
        return std::format(
            "VM catch-up: frames={} slow={} below_engage={} engaged={} avg_frame_ms={:.2f} extra_cycles={} with_tasklets={} extra_calls={} leftover_tasklets={} idle_stops={} "
            "time_stops={} blocked_stops={} blocked_skips={} front_skips={} order_rebuilds={} guard_violations={} direct_changes={} frozen_stops={} held_frames={} overrun_pauses={} gate_closes={} extra_ms_per_frame={:.4f} max_frame_extra_ms={:.3f} max_update_ms={:.3f} "
            "max_batch_ms={:.3f} slowest_batch_tasklets={} max_batch_tasklets={} "
            "scan_ms_per_frame={:.4f} max_scan_ms={:.3f} max_scan_queue={} max_scan_overflow={} "
            "frame_work_ms_per_frame={:.4f} max_frame_work_ms={:.3f} max_frame_ms={:.3f} long_gaps={} max_gap_ms={:.3f}",
            stats.frames, stats.slowFrames, stats.belowEngageFrames, stats.engagedFrames,
            stats.intervalMS / frames, stats.cycles,
            stats.taskletCycles, stats.extraCalls, stats.leftoverTasklets, stats.idleStops,
            stats.timeStops, stats.blockedStops, stats.blockedSkips,
            stats.frontSkips, stats.orderRebuilds, stats.guardViolations, stats.directChanges,
            stats.frozenStops, stats.heldFrames,
            stats.overrunPauses, stats.gateCloses, stats.extraMS / frames, stats.maxFrameExtraMS, stats.maxUpdateMS,
            stats.maxBatchMS, stats.slowestBatchTasklets, stats.maxBatchTasklets,
            milliseconds(stats.scan.sumNS) / frames, milliseconds(stats.scan.maxNS), stats.scan.maxQueue, stats.scan.maxOverflow,
            milliseconds(stats.frameWork.sumNS) / frames, milliseconds(stats.frameWork.maxNS),
            stats.maxFrameMS, stats.longGaps, stats.maxGapMS);
    }
}
