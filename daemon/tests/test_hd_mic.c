/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2024 EarPort Contributors
 *
 * HD microphone: the automatic gain, and the system's FFmpeg opening the
 * AAC-ELD decoder (a distribution package fails here, not on users). No
 * PipeWire: package builders don't run it.
 */

/* Exercise the actual stream callbacks with a virtual clock, no audio server. */
#include "../src/hd_mic.c"
#include "mic_audio_fixture.h"

/* Soft speech gets the full +24 dB; a frame that would clip lowers the gain
 * at once, never under x1; it comes back slowly */
static void test_gain(void)
{
    g_assert_cmpfloat(hd_mic_next_gain(16, 0.005f), ==, 16);
    g_assert_cmpfloat(hd_mic_next_gain(16, 0), ==, 16);

    float loud = hd_mic_next_gain(16, 0.25f);
    g_assert_cmpfloat_with_epsilon(loud, 2, 1e-6);
    g_assert_cmpfloat(0.25f * loud, <=, 1);
    g_assert_cmpfloat(hd_mic_next_gain(16, 0.9f), ==, 1);

    float gain = loud;
    int frames = 0;
    while (gain < 16 && frames < 1000) {
        gain = hd_mic_next_gain(gain, 0.005f);
        frames++;
    }
    /* 7.5 ms frames: from x2 to x16 in about 1.5 s */
    g_assert_cmpint(frames, >, 150);
    g_assert_cmpint(frames, <, 250);
}

static void test_decoder(void)
{
    g_assert_true(hd_mic_can_decode());
}

typedef struct {
    unsigned starts, stops, notifications, renewals, resets;
    bool blocked, preserve;
} Events;

static void sent(const uint8_t *packet, size_t size, void *data)
{
    Events *events = data;
    if (size == AAP_MIC_START_SIZE && !memcmp(packet, AAP_PKT_MIC_START, size))
        events->starts++;
    else if (size == AAP_MIC_STOP_SIZE && !memcmp(packet, AAP_PKT_MIC_STOP, size))
        events->stops++;
    else if (size == AAP_REQUEST_NOTIF_SIZE && !memcmp(packet, AAP_PKT_REQUEST_NOTIFICATIONS, size))
        events->notifications++;
    else
        g_assert_not_reached();
}

static bool allowed(void *data)
{
    return !((Events *)data)->blocked;
}

static bool preserve(void *data)
{
    return ((Events *)data)->preserve;
}

static void recover(bool full, void *data)
{
    Events *events = data;
    if (full)
        events->resets++;
    else
        events->renewals++;
}

static void changed(bool capturing, void *data)
{
    (void)capturing;
    (void)data;
}

static HdMic *recording(Events *events)
{
    HdMic *mic = g_new0(HdMic, 1);
    mic->callbacks = (HdMicCallbacks){ .send = sent, .capture_changed = changed,
                                      .recover = recover, .can_retry = allowed,
                                      .preserve_link = preserve };
    mic->user_data = events;
    mic->enabled = mic->connected = mic->ready = true;
    mic->links = g_hash_table_new(NULL, NULL);
    g_hash_table_add(mic->links, GUINT_TO_POINTER(1));
    g_assert_true(open_decoder(mic));
    start_capture(mic);
    g_assert_cmpuint(events->starts, ==, 1);
    return mic;
}

static void quiet_audio(HdMic *mic)
{
    AapParsedPacket p;
    g_assert_cmpint(aap_parse_packet(mic_fixture_packet, sizeof(mic_fixture_packet), &p),
                    ==, AAP_PARSE_OK);
    hd_mic_audio(mic, &p.data.mic_audio);
    g_assert_cmpuint(mic->ring_fill, >, 0);
}

static void test_stalled(void)
{
    Events events = {0};
    HdMic *mic = recording(&events);
    gint64 deadline = mic->retry_at;
    hd_mic_set_ready(mic); /* Another battery packet. */
    hd_mic_audio(mic, &(AapMicAudio){0});
    check_stream(mic, deadline - 1);
    g_assert_cmpuint(events.starts, ==, 1);
    check_stream(mic, deadline);
    g_assert_cmpuint(events.starts, ==, 2);
    g_assert_cmpuint(events.stops, ==, 1);
    g_assert_cmpuint(events.notifications, ==, 1);
    check_stream(mic, deadline + 3 * G_USEC_PER_SEC);
    g_assert_cmpuint(events.renewals, ==, 1);
    hd_mic_reopening(mic);
    check_stream(mic, mic->handshake_deadline - 1);
    g_assert_cmpuint(events.starts, ==, 2);
    hd_mic_set_ready(mic);
    hd_mic_set_ready(mic);
    g_assert_cmpuint(events.starts, ==, 3);
    quiet_audio(mic);
    /* One packet has just 30 ms, below the 40 ms playback threshold. */
    g_assert_cmpuint(mic->retries, ==, 2);
    quiet_audio(mic);
    g_assert_cmpuint(mic->retries, ==, 0);
    check_stream(mic, mic->retry_at - 1);
    g_assert_cmpuint(events.starts, ==, 3);
    /* A second failure during the same recording starts at the first step. */
    check_stream(mic, mic->retry_at);
    g_assert_cmpuint(events.starts, ==, 4);
    g_assert_cmpuint(events.resets, ==, 0);
    hd_mic_free(mic);
}

static void test_partial_during_playback(void)
{
    Events events = { .preserve = true };
    HdMic *mic = recording(&events);
    quiet_audio(mic);
    check_stream(mic, mic->retry_at);
    quiet_audio(mic);
    size_t buffered = mic->ring_fill;
    const int delays[] = { 4, 8, 16, 16 };
    for (unsigned i = 0; i < G_N_ELEMENTS(delays); i++) {
        gint64 deadline = mic->retry_at;
        check_stream(mic, deadline - 1);
        g_assert_cmpuint(events.starts, ==, 2 + i);
        check_stream(mic, deadline);
        g_assert_cmpint(mic->retry_at - deadline, ==, delays[i] * G_USEC_PER_SEC);
        g_assert_cmpuint(events.starts, ==, 3 + i);
        g_assert_cmpuint(events.stops, ==, 1);
        g_assert_cmpuint(mic->ring_fill, ==, buffered);
        g_assert_cmpuint(events.renewals + events.resets, ==, 0);
    }
    quiet_audio(mic);
    g_assert_cmpuint(mic->retries + mic->stream_retries, ==, 0);
    check_stream(mic, mic->retry_at);
    check_stream(mic, mic->retry_at);
    events.preserve = false;
    check_stream(mic, mic->retry_at);
    g_assert_cmpuint(events.renewals, ==, 1);
    events.preserve = true;
    check_stream(mic, mic->retry_at);
    g_assert_cmpuint(events.resets, ==, 0);
    hd_mic_free(mic);
}

static void test_retry_limits(void)
{
    Events events = {0};
    HdMic *mic = recording(&events);
    for (int i = 0; i < 3; i++)
        check_stream(mic, mic->retry_at);
    g_assert_cmpuint(events.resets, ==, 1);
    gint64 next = mic->retry_at;
    check_stream(mic, next - 1);
    g_assert_cmpuint(events.starts, ==, 2);
    check_stream(mic, next);
    g_assert_cmpuint(events.starts, ==, 3);
    g_assert_cmpuint(events.resets, ==, 1);
    quiet_audio(mic);
    hd_mic_set_connected(mic, false);
    g_assert_cmpuint(mic->close_id, !=, 0);
    g_assert_cmpuint(mic->ring_fill, ==, 0);
    g_assert_true(hd_mic_in_use(mic));
    check_stream(mic, mic->retry_at);
    g_assert_cmpuint(events.starts, ==, 3);
    hd_mic_free(mic);
}

static void test_inhibited(void)
{
    Events events = {0};
    HdMic *mic = recording(&events);
    bool muted;
    g_assert_true(hd_mic_toggle_mute(mic, &muted));
    check_stream(mic, mic->retry_at);
    g_assert_false(hd_mic_in_use(mic));
    hd_mic_toggle_mute(mic, &muted);
    events.blocked = true;
    check_stream(mic, mic->retry_at);
    events.blocked = false;
    on_global_remove(mic, 1);
    check_stream(mic, mic->retry_at);
    g_assert_cmpuint(events.starts, ==, 1);
    g_assert_cmpuint(events.renewals, ==, 0);
    stop_capture(mic);
    g_assert_cmpuint(mic->watchdog_id, ==, 0);
    hd_mic_free(mic);
}

static void test_metadata_timing(void)
{
    for (int mode = 0; mode < 3; mode++) {
        Events events = {0};
        HdMic *mic = recording(&events);
        check_stream(mic, mic->retry_at);
        check_stream(mic, mic->retry_at);
        hd_mic_reopening(mic);
        if (mode == 0)
            hd_mic_set_metadata(mic);
        hd_mic_set_ready(mic);
        if (mode != 0) {
            g_assert_cmpint(mic->retry_at - g_get_monotonic_time(), >, 19 * G_USEC_PER_SEC);
            if (mode == 2)
                mic->partial_start_us -= 10 * G_USEC_PER_SEC;
            hd_mic_set_metadata(mic);
            hd_mic_set_metadata(mic);
        }
        g_assert_cmpuint(events.starts, ==, mode == 2 ? 4 : 3);
        g_assert_cmpint(mic->retry_at - g_get_monotonic_time(), <=, 3 * G_USEC_PER_SEC);
        check_stream(mic, mic->retry_at - 1);
        g_assert_cmpuint(events.resets, ==, 0);
        check_stream(mic, mic->retry_at);
        g_assert_cmpuint(events.resets, ==, 1);
        hd_mic_free(mic);
    }
}

static void test_missing_handshake(void)
{
    Events events = {0};
    HdMic *mic = recording(&events);
    hd_mic_reopening(mic);
    check_stream(mic, mic->handshake_deadline);
    check_stream(mic, mic->handshake_deadline - 1);
    g_assert_cmpuint(events.renewals, ==, 1);
    g_assert_cmpuint(events.starts, ==, 1);
    hd_mic_set_ready(mic);
    g_assert_cmpuint(events.starts, ==, 2);
    hd_mic_free(mic);
}

static void test_digital_zero(void)
{
    Events events = {0};
    HdMic *mic = recording(&events);
    const float zeros[480] = {0};
    const float quiet[] = { 1e-12f };
    gint64 now = g_get_monotonic_time();
    ring_push(mic, zeros, G_N_ELEMENTS(zeros));
    g_assert_cmpint(mic->zero_since, >, 0);
    ring_push(mic, quiet, 1);
    g_assert_cmpint(mic->zero_since, ==, 0);
    for (int i = 0; i < 3; i++) {
        ring_push(mic, zeros, G_N_ELEMENTS(zeros));
        now += 6 * G_USEC_PER_SEC;
        mic->retry_at = now + 2 * G_USEC_PER_SEC;
        check_stream(mic, now);
    }
    g_assert_cmpuint(events.starts, ==, 2);
    g_assert_cmpuint(events.renewals, ==, 0);
    g_assert_cmpuint(events.resets, ==, 0);
    hd_mic_free(mic);
}

static void test_server_retry(void)
{
    Events events = {0};
    HdMic *mic = recording(&events);
    on_core_error(mic, PW_ID_CORE, 0, -EPIPE, "test disconnect");
    guint retry = mic->retry_id;
    g_assert_cmpuint(retry, >, 0);
    on_stream_state(mic, PW_STREAM_STATE_PAUSED, PW_STREAM_STATE_ERROR, "test failure");
    g_assert_cmpuint(mic->retry_id, ==, retry);
    hd_mic_set_enabled(mic, false);
    g_assert_cmpuint(mic->retry_id, ==, 0);
    g_assert_cmpuint(mic->watchdog_id, ==, 0);
    hd_mic_free(mic);
}

int main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/hd-mic/gain", test_gain);
    g_test_add_func("/hd-mic/decoder", test_decoder);
    g_test_add_func("/hd-mic/stalled", test_stalled);
    g_test_add_func("/hd-mic/partial-during-playback", test_partial_during_playback);
    g_test_add_func("/hd-mic/retry-limits", test_retry_limits);
    g_test_add_func("/hd-mic/inhibited", test_inhibited);
    g_test_add_func("/hd-mic/metadata-timing", test_metadata_timing);
    g_test_add_func("/hd-mic/missing-handshake", test_missing_handshake);
    g_test_add_func("/hd-mic/digital-zero", test_digital_zero);
    g_test_add_func("/hd-mic/server-retry", test_server_retry);
    return g_test_run();
}
