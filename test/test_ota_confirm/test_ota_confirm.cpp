// Host tests for the post-OTA confirmation rule (instruments#126,
// include/ota_confirm.h).

#include <unity.h>

#include "ota_confirm.h"

using ota_confirm::decide;
using ota_confirm::Outcome;

void setUp(void) {
}
void tearDown(void) {
}

// The bug: rollback off, so the image is never PENDING_VERIFY. With the
// marker saved before the reboot and the device on the new partition, the
// confirm must still go out.
static void test_marker_on_new_partition_confirms_without_rollback() {
    TEST_ASSERT_EQUAL((int)Outcome::Confirm, (int)decide(false, "job-42", "app1", "app1"));
}

static void test_marker_but_old_partition_reports_failed() {
    TEST_ASSERT_EQUAL((int)Outcome::Failed, (int)decide(false, "job-42", "app1", "app0"));
    TEST_ASSERT_EQUAL((int)Outcome::Failed, (int)decide(false, "job-42", "app1", nullptr));
}

static void test_no_marker_follows_partition_state() {
    TEST_ASSERT_EQUAL((int)Outcome::None, (int)decide(false, "", "", "app0"));
    TEST_ASSERT_EQUAL((int)Outcome::None, (int)decide(false, nullptr, nullptr, "app0"));
    // Rollback builds, or an OTA that did not come from the manager.
    TEST_ASSERT_EQUAL((int)Outcome::Confirm, (int)decide(true, "", "", "app1"));
}

static void test_marker_without_target_trusts_only_partition_state() {
    TEST_ASSERT_EQUAL((int)Outcome::None, (int)decide(false, "job-42", "", "app1"));
    TEST_ASSERT_EQUAL((int)Outcome::Confirm, (int)decide(true, "job-42", "", "app1"));
}

// Rollback builds keep working when the marker also matches.
static void test_pending_verify_with_matching_marker_confirms() {
    TEST_ASSERT_EQUAL((int)Outcome::Confirm, (int)decide(true, "job-42", "app1", "app1"));
}

// Which manager replies end the retries (the marker is then cleared).
static void test_answered_codes() {
    TEST_ASSERT_TRUE(ota_confirm::answered(200));
    TEST_ASSERT_TRUE(ota_confirm::answered(204));
    // Job already closed (e.g. by the manager's heartbeat match) or deleted.
    TEST_ASSERT_TRUE(ota_confirm::answered(404));
    TEST_ASSERT_FALSE(ota_confirm::answered(-1));  // no connection
    TEST_ASSERT_FALSE(ota_confirm::answered(401));
    TEST_ASSERT_FALSE(ota_confirm::answered(500));
    TEST_ASSERT_FALSE(ota_confirm::answered(503));
}

int main(int, char **) {
    UNITY_BEGIN();
    RUN_TEST(test_marker_on_new_partition_confirms_without_rollback);
    RUN_TEST(test_marker_but_old_partition_reports_failed);
    RUN_TEST(test_no_marker_follows_partition_state);
    RUN_TEST(test_marker_without_target_trusts_only_partition_state);
    RUN_TEST(test_pending_verify_with_matching_marker_confirms);
    RUN_TEST(test_answered_codes);
    return UNITY_END();
}
