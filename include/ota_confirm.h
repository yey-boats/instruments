#pragma once
// Post-OTA confirmation rule (instruments#126). Pure, host-tested.
//
// A manager-pull OTA ends with `rebooting`; the manager closes the job only
// when the new image POSTs /devices/:id/firmware/confirm. The device used to
// arm that confirm only when the running image was ESP_OTA_IMG_PENDING_VERIFY,
// a state that exists only with bootloader app rollback enabled. Shipped
// builds have rollback off, so the confirm never went out and every job
// stayed `rebooting`.
//
// Now the OTA task saves a marker in NVS just before the reboot: the job id
// and the label of the partition it installed to. The next boot decides with
// this rule; the marker is cleared once the manager has the answer.
#include <string.h>

namespace ota_confirm {

enum class Outcome {
    None,     // no OTA to report
    Confirm,  // the new image is running: POST /firmware/confirm
    Failed,   // the device came back on the old image: report the job failed
};

// pending_verify: the running image is in ESP_OTA_IMG_PENDING_VERIFY
//                 (rollback builds; also covers an OTA from another path).
// marker_job:     job id saved before the manager-pull reboot, "" if none.
// marker_target:  partition label that OTA installed to, "" if none.
// running:        partition label this boot runs from.
inline Outcome decide(bool pending_verify, const char *marker_job, const char *marker_target,
                      const char *running) {
    const bool marker = marker_job && *marker_job;
    if (!marker) return pending_verify ? Outcome::Confirm : Outcome::None;
    // A marker without a target (older firmware wrote none) cannot be
    // checked: confirm only what the partition state proves.
    if (!marker_target || !*marker_target) return pending_verify ? Outcome::Confirm : Outcome::None;
    if (running && strcmp(marker_target, running) == 0) return Outcome::Confirm;
    return Outcome::Failed;
}

// Whether the manager's reply to the confirm (or the failure report) settles
// it, so the marker can go. 2xx: accepted. 404: the manager has no such open
// job (already closed, for example by its own heartbeat-on-version match, or
// deleted): retrying on every heartbeat would never succeed. Anything else
// (network error, 401, 5xx) is retried on the next heartbeat.
inline bool answered(int http_code) {
    return (http_code >= 200 && http_code < 300) || http_code == 404;
}

}  // namespace ota_confirm
