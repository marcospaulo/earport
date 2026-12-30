/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * SPDX-FileCopyrightText: 2024 EarPort Contributors
 */

#include "autoconnect.h"
#include "aap_protocol.h"
#include "airpods_state.h"
#include "ble_proximity.h"
#include "ble_scanner.h"
#include "bluez_monitor.h"
#include "config.h"

#include <gio/gio.h>
#include <string.h>

/* Scanning keeps bluetoothd, the system bus and the shell's Bluetooth code
 * busy (measured: ~4% CPU for bluetoothd when continuous), but AirPods
 * nearby answer within 0.5 s. So scan in short bursts that end at their
 * first advert, and scan right away when playback starts. Retry only after
 * a fresh advert confirms the buds are still worn and free. */
#ifndef SCAN_INTERVAL_MS
#define SCAN_INTERVAL_MS 30000
#endif
#ifndef SCAN_BURST_MS
#define SCAN_BURST_MS 3000
#endif
/* While the computer is in use, AirPods put in should come quickly */
#ifndef IN_USE_SCAN_INTERVAL_MS
#define IN_USE_SCAN_INTERVAL_MS 4000
#endif
/* Long enough for AirPods paused on another device to report it (2-3 s) */
#ifndef PLAYBACK_WINDOW_MS
#define PLAYBACK_WINDOW_MS 15000
#endif
#ifndef AUTOCONNECT_COOLDOWN_MS
#define AUTOCONNECT_COOLDOWN_MS 30000
#endif
#ifndef RECOVERY_DELAY_MS
#define RECOVERY_DELAY_MS 1500
#endif
#ifndef RECOVERY_WINDOW_MS
#define RECOVERY_WINDOW_MS 25000
#endif
#define RECOVERY_WINDOW_US (RECOVERY_WINDOW_MS * (gint64)1000)
#define TIMEOUT_WINDOW_US (120 * G_USEC_PER_SEC)
#define MAX_RETRIES 2
#define DEFAULT_ADAPTER_PATH "/org/bluez/hci0"
/* Not seen for this long: away, or the keys changed */
#define NEARBY_TIMEOUT_MS (2 * SCAN_INTERVAL_MS + SCAN_INTERVAL_MS / 2)
/* The case advertises every 2-16 s, less often than the pods: refresh it
 * with a longer scan every minute, also while the AirPods are connected
 * here (they don't know it once out of it). Less often when it was not
 * found (left somewhere else). */
#ifndef CASE_REFRESH_MS
#define CASE_REFRESH_MS 50000   /* Every other scan cycle */
#endif
#define CASE_ABSENT_RETRY_MS (6 * CASE_REFRESH_MS)
#define CASE_BURST_MS (CASE_REFRESH_MS * 2 / 5)
#define CASE_TIMEOUT_MS (2 * CASE_REFRESH_MS + CASE_REFRESH_MS * 6 / 5)

/* A BlueZ reply may outlive the scan, the watched pair or the daemon. */
typedef struct {
    AutoConnect *owner;
    GCancellable *lifetime;
} Attempt;

struct AutoConnect {
    bool enabled;
    bool airpods_connected;      /* Connected to this computer */

    BleScanner *ble_scanner;
    char *adapter_path;
    char *irk_address;           /* AirPods the IRK belongs to */
    uint8_t irk[AAP_PROXIMITY_KEY_SIZE];
    bool has_irk;
    bool pro3_idle_08;
    uint16_t advertised_model;
    uint8_t enc[AAP_PROXIMITY_KEY_SIZE];   /* Decrypts the battery */
    bool has_enc;
    uint16_t model;              /* AirPodsModel, 0 until known */

    AutoConnectNearbyCallback nearby_callback;
    void *nearby_user_data;
    gint64 nearby_seen_us;       /* Last advert while not connected here */
    AutoConnectCaseCallback case_callback;
    gint64 case_seen_us;         /* Last advert of the case */
    gint64 case_burst_us;        /* Last scan long enough for the case */
    bool case_burst_active;      /* The current scan waits for the case */
    bool streaming;            /* This pair is playing or recording here */
    bool case_missed;            /* The last one did not see it */

    AutoConnectInUseCallback in_use_callback;
    void *in_use_user_data;
    AutoConnectInUseCallback playing;
    void *playing_data;
    bool lost_link;
    gint64 mic_reset_until_us;
    gint64 last_mic_reset_us;
    gint64 last_recovery_us, prior_recovery_us;

    guint scan_timer_id;         /* Periodic short scans */
    gint64 pods_burst_us;        /* Last periodic scan for the pods */
    guint burst_timer_id;        /* End of the current short scan */
    guint playback_window_id;    /* Waiting for an advert after playback started */
    bool playback_pending;
    bool playback_seen_busy;     /* Saw them in use while waiting */
    bool prev_in_ear_known;
    bool prev_in_ear;
    gint64 pods_seen_us;         /* Last advert of the pods, or when they left here */
    gint64 last_attempt_us;
    Attempt *attempt;
    guint retry_timer_id;
    unsigned retries;
    gint64 recover_until_us;
    bool first_scan;
    bool retry_idle;            /* The original request allowed an idle host */
};

/* Whole seconds let GLib group the wakeups; tests shorten the delays */
static guint add_timeout(guint ms, GSourceFunc function, gpointer data)
{
    return ms % 1000 == 0 ? g_timeout_add_seconds(ms / 1000, function, data)
                          : g_timeout_add(ms, function, data);
}

static gboolean scan_cycle_cb(gpointer user_data);

static void cancel_recovery(AutoConnect *ac)
{
    if (ac->attempt != NULL) {
        g_cancellable_cancel(ac->attempt->lifetime);
        ac->attempt->owner = NULL;
        ac->attempt = NULL;
    }
    if (ac->retry_timer_id != 0) {
        g_source_remove(ac->retry_timer_id);
        ac->retry_timer_id = 0;
    }
    ac->recover_until_us = 0;
    ac->retries = 0;
    ac->retry_idle = false;
    ac->lost_link = false;
    ac->mic_reset_until_us = 0;
}

static gboolean rescan(gpointer user_data)
{
    AutoConnect *ac = user_data;
    ac->retry_timer_id = 0;
    if (ac->enabled && !ac->airpods_connected && ac->has_irk)
        scan_cycle_cb(ac);
    return G_SOURCE_REMOVE;
}

static void on_device_connect_done(bool connected, const char *error, void *user_data)
{
    g_autofree Attempt *attempt = user_data;
    AutoConnect *ac = attempt->owner;
    g_object_unref(attempt->lifetime);
    if (ac == NULL)
        return;
    ac->attempt = NULL;
    if (connected)
        return;
    g_message("Automatic audio connection failed: %s", error);
    if (ac->retries >= MAX_RETRIES)
        return;
    ac->retries++;
    ac->recover_until_us = g_get_monotonic_time() + RECOVERY_WINDOW_US;
    ac->retry_timer_id = g_timeout_add(RECOVERY_DELAY_MS * ac->retries, rescan, ac);
}

static bool can_recover(AutoConnect *ac, gint64 now)
{
    return !ac->prior_recovery_us || now - ac->prior_recovery_us >= 60 * G_USEC_PER_SEC;
}

bool autoconnect_prepare_mic_reset(AutoConnect *ac, const char *device_path)
{
    gint64 now = g_get_monotonic_time();
    if (!ac->enabled || !ac->airpods_connected || !ac->has_irk || !can_recover(ac, now) ||
        (ac->last_mic_reset_us && now - ac->last_mic_reset_us < 120 * G_USEC_PER_SEC))
        return false;
    g_autofree char *watched = bluez_device_path(ac->adapter_path, ac->irk_address);
    if (g_strcmp0(device_path, watched) != 0)
        return false;
    ac->last_mic_reset_us = now;
    ac->mic_reset_until_us = now + 10 * G_USEC_PER_SEC;
    return true;
}

void autoconnect_cancel_mic_reset(AutoConnect *ac)
{
    ac->mic_reset_until_us = 0;
}

/* BlueZ can emit Disconnected before or after Connected=false. Keep the
 * reason for the followed pair, and only act after BOTH signals. */
void autoconnect_link_closed(AutoConnect *ac, const char *device_path, AutoConnectLoss reason)
{
    if (!ac->enabled || !ac->has_irk)
        return;
    g_autofree char *watched = bluez_device_path(ac->adapter_path, ac->irk_address);
    if (g_strcmp0(device_path, watched) != 0)
        return;

    gint64 now = g_get_monotonic_time();
    bool mic_reset = ac->mic_reset_until_us > now;
    cancel_recovery(ac);
    if (reason != AUTOCONNECT_LOCAL || mic_reset) {
        /* Don't fight a phone that repeatedly takes the pods back, even
         * if BlueZ briefly reported success on every attempt. */
        if (!can_recover(ac, now))
            return;
        ac->lost_link = true;
        /* During a call the first fresh advert may take longer than 25 s.
         * Never extend a remote takeover or an intentional disconnect. */
        bool active_timeout = reason == AUTOCONNECT_TIMEOUT &&
                              ac->playing && ac->playing(ac->playing_data);
        ac->recover_until_us = now + (active_timeout ? TIMEOUT_WINDOW_US : RECOVERY_WINDOW_US);
        ac->retry_timer_id = g_timeout_add(RECOVERY_DELAY_MS, rescan, ac);
    }
}

static void try_connect(AutoConnect *ac, const char *reason, bool recovery, bool allow_idle)
{
    gint64 now = g_get_monotonic_time();
    if (ac->attempt != NULL || ac->retry_timer_id != 0)
        return;
    if (!recovery && ac->last_attempt_us > 0 &&
        now - ac->last_attempt_us < AUTOCONNECT_COOLDOWN_MS * 1000)
        return;
    if (!recovery) {
        ac->lost_link = false;
        ac->retries = 0;
    } else if (ac->lost_link && !ac->retries) {
        ac->prior_recovery_us = ac->last_recovery_us;
        ac->last_recovery_us = now;
    }
    ac->recover_until_us = 0;
    ac->last_attempt_us = now;
    ac->retry_idle = allow_idle;
    ac->attempt = g_new0(Attempt, 1);
    ac->attempt->owner = ac;
    ac->attempt->lifetime = g_cancellable_new();

    g_autofree char *path = bluez_device_path(ac->adapter_path, ac->irk_address);
    g_message("Connecting to the AirPods automatically (%s)", reason);
    bluez_device_connect(path, ac->attempt->lifetime, on_device_connect_done, ac->attempt);
}

static bool in_use(AutoConnect *ac)
{
    return ac->in_use_callback != NULL && ac->in_use_callback(ac->in_use_user_data);
}

static bool case_wanted(AutoConnect *ac)
{
    return ac->has_enc && airpods_model_has_ble_case((AirPodsModel)ac->model);
}

static bool ble_address_is_ours(const char *address, const uint8_t *data, size_t len,
                                void *user_data)
{
    AutoConnect *ac = user_data;
    int level;
    bool charging;
    return (ac->has_irk && proximity_address_matches(ac->irk, address)) ||
           (case_wanted(ac) && proximity_decrypt_case(ac->enc, data, len, &level, &charging));
}

static bool case_fresh(AutoConnect *ac)
{
    return ac->case_seen_us > 0 &&
           g_get_monotonic_time() - ac->case_seen_us < CASE_REFRESH_MS * 1000;
}

/* Done with this scan: what it was for has been seen */
static void maybe_stop_scan(AutoConnect *ac, bool pods_seen)
{
    if (!ac->playback_pending && (pods_seen || ac->airpods_connected) &&
        (case_fresh(ac) || !ac->case_burst_active))
        ble_scanner_stop(ac->ble_scanner);
}

static void on_case_advert(AutoConnect *ac, int level, bool charging)
{
    ac->case_seen_us = g_get_monotonic_time();
    ac->case_missed = false;
    if (ac->case_callback != NULL)
        ac->case_callback(level, charging, ac->nearby_user_data);
    maybe_stop_scan(ac, false);
}

static void case_gone(AutoConnect *ac)
{
    if (ac->case_seen_us == 0)
        return;
    ac->case_seen_us = 0;
    if (ac->case_callback != NULL)
        ac->case_callback(-1, false, ac->nearby_user_data);
}

static void end_playback_wait(AutoConnect *ac)
{
    ac->playback_pending = false;
    if (ac->playback_window_id > 0) {
        g_source_remove(ac->playback_window_id);
        ac->playback_window_id = 0;
    }
    ble_scanner_stop(ac->ble_scanner);
}

/* Decide on playback started here, now that we know what the AirPods do */
static void evaluate_playback_trigger(AutoConnect *ac, const ProximityInfo *info)
{
    if (autoconnect_allowed(info, AUTOCONNECT_TRIGGER_PLAYBACK)) {
        end_playback_wait(ac);
        try_connect(ac, "playback started", false, true);
    } else if (autoconnect_worth_waiting(info)) {
        /* Maybe just paused on the other device: keep watching until the
         * end of the window */
        ac->playback_seen_busy = true;
    } else {
        end_playback_wait(ac);
        g_message(info->in_ear ? "Not connecting: the AirPods are in use by another device"
                               : "Not connecting: the AirPods are not in the ears");
    }
}

static void on_ble_advert(const char *address, const uint8_t *data, size_t len, void *user_data)
{
    (void)address;
    AutoConnect *ac = user_data;
    ProximityInfo info;
    int case_level;
    bool case_charging;

    if (case_wanted(ac) && proximity_decrypt_case(ac->enc, data, len, &case_level, &case_charging)) {
        on_case_advert(ac, case_level, case_charging);
        return;
    }

    if (!proximity_parse(data, len, &info) || ac->airpods_connected)
        return;
    /* Only an explicitly configured pair can reinterpret this signal.
     * Apply it before both the nearby status and the connection decision.
     * A reported idle host still needs a normal local trigger. */
    if (ac->pro3_idle_08 && info.model == AIRPODS_MODEL_PRO_3 &&
        info.connection_state == PROXIMITY_CONN_UNCLASSIFIED)
        info.connection_state = PROXIMITY_CONN_IDLE;
    ac->advertised_model = info.model;
    if (info.model != ac->model)
        autoconnect_set_model(ac, info.model);

    /* Battery of AirPods used by another device (or idle in their case) */
    ProximityBattery battery;
    if (ac->has_enc && proximity_decrypt_battery(ac->enc, data, len, &info, &battery)) {
        ac->nearby_seen_us = g_get_monotonic_time();
        if (ac->nearby_callback != NULL)
            ac->nearby_callback(&battery, &info, ac->nearby_user_data);
    }

    /* Away for a while (in their case, closed, or out of range): back in
     * the ears now is a put in */
    gint64 now = g_get_monotonic_time();
    if (now - ac->pods_seen_us > NEARBY_TIMEOUT_MS * (gint64)1000) {
        ac->prev_in_ear = false;
        ac->prev_in_ear_known = true;
    }
    ac->pods_seen_us = now;

    /* No new in-ear edge after a radio drop. Check playback again on
     * each fresh advert, including after a failed recovery attempt. */
    bool resume = ac->recover_until_us > now;
    bool login = ac->first_scan && in_use(ac);
    ac->first_scan = false;
    if (ac->enabled && (resume || login) && ac->retry_timer_id == 0) {
        bool allow_idle = login || (ac->lost_link ? ac->playing && ac->playing(ac->playing_data)
                                                  : ac->retry_idle && in_use(ac));
        if (autoconnect_allowed(&info, allow_idle ? AUTOCONNECT_TRIGGER_PLAYBACK
                                                  : AUTOCONNECT_TRIGGER_EARS))
            try_connect(ac, login ? "already wearing at login" : "worn and available again",
                        true, allow_idle);
        else if (!info.in_ear ||
                 (info.connection_state != PROXIMITY_CONN_UNCLASSIFIED &&
                  !(ac->lost_link && allow_idle &&
                    info.connection_state == PROXIMITY_CONN_HANGING_UP)))
            ac->recover_until_us = 0;
        /* A just-ended session can briefly report hanging up. Wait for a
         * fresh idle advert within the same window, never connect on it. */
    }

    /* React to the pods being put in, not to them being in: after a manual
     * disconnection, AirPods still in the ears must stay disconnected. With
     * the computer in use, as explicit a choice as starting playback here. */
    if (ac->enabled && !resume && !login && ac->prev_in_ear_known && !ac->prev_in_ear && info.in_ear) {
        bool here = in_use(ac);
        if (autoconnect_allowed(&info, here ? AUTOCONNECT_TRIGGER_PLAYBACK
                                            : AUTOCONNECT_TRIGGER_EARS))
            try_connect(ac, here ? "AirPods put in, computer in use" : "AirPods put in",
                        false, here);
        else
            g_message(info.connection_state == PROXIMITY_CONN_IDLE
                          ? "Not connecting the AirPods put in: on another device, computer not in use"
                          : "Not connecting the AirPods put in: in use by another device");
    }
    ac->prev_in_ear = info.in_ear;
    ac->prev_in_ear_known = true;

    if (ac->playback_pending)
        evaluate_playback_trigger(ac, &info);
    else
        /* Just opened, the case still reads closed for half a second */
        maybe_stop_scan(ac, !info.in_case || info.lid_open);
}

static gboolean playback_window_cb(gpointer user_data)
{
    AutoConnect *ac = user_data;
    ac->playback_window_id = 0;
    ac->playback_pending = false;
    ble_scanner_stop(ac->ble_scanner);
    g_message(ac->playback_seen_busy ? "Not connecting: the AirPods did not report availability"
                                     : "Not connecting: the AirPods were not seen nearby");
    return G_SOURCE_REMOVE;
}

/* Once connected there is no reason to keep scanning for the buds.
 * A case refresh can otherwise keep discovery running for 20 seconds.
 * An interrupted refresh should be eligible again at the next idle tick. */
static void stop_connected_scan(AutoConnect *ac)
{
    if (ac->burst_timer_id) {
        g_source_remove(ac->burst_timer_id);
        ac->burst_timer_id = 0;
    }
    if (ac->case_burst_active) {
        if (!case_fresh(ac)) {
            ac->case_burst_us = 0;
            ac->case_missed = false;
        }
        ac->case_burst_active = false;
    }
    ble_scanner_stop(ac->ble_scanner);
}

void autoconnect_set_streaming(AutoConnect *ac, bool streaming)
{
    ac->streaming = ac->airpods_connected && streaming;
    if (ac->streaming)
        stop_connected_scan(ac);
}

void autoconnect_on_playback_started(AutoConnect *ac)
{
    if (ac->airpods_connected) {
        stop_connected_scan(ac);
        return;
    }
    if (!ac->enabled || !ac->has_irk || ac->attempt != NULL)
        return;

    /* The AirPods' state may have changed since the last periodic scan:
     * look at them now, it takes about half a second */
    ac->playback_pending = true;
    ac->playback_seen_busy = false;
    if (ac->playback_window_id > 0)
        g_source_remove(ac->playback_window_id);
    ac->playback_window_id = add_timeout(PLAYBACK_WINDOW_MS, playback_window_cb, ac);
    ble_scanner_start(ac->ble_scanner);
}

void autoconnect_set_in_use_callback(AutoConnect *ac, AutoConnectInUseCallback callback,
                                     void *user_data)
{
    ac->in_use_callback = callback;
    ac->in_use_user_data = user_data;
}

void autoconnect_set_playing_callback(AutoConnect *ac, AutoConnectInUseCallback callback,
                                      void *user_data)
{
    ac->playing = callback;
    ac->playing_data = user_data;
}

static gboolean burst_end_cb(gpointer user_data)
{
    AutoConnect *ac = user_data;
    ac->burst_timer_id = 0;
    if (ac->case_burst_active)
        ac->case_missed = !case_fresh(ac);
    ac->case_burst_active = false;
    /* AirPods or case away: no advert came, stop anyway */
    if (!ac->playback_pending)
        ble_scanner_stop(ac->ble_scanner);
    return G_SOURCE_REMOVE;
}

/* Periodic short scan, to notice the pods being put in */
static void nearby_gone(AutoConnect *ac)
{
    if (ac->nearby_seen_us == 0)
        return;
    ac->nearby_seen_us = 0;
    if (ac->nearby_callback != NULL)
        ac->nearby_callback(NULL, 0, ac->nearby_user_data);
}

static gboolean scan_cycle_cb(gpointer user_data)
{
    AutoConnect *ac = user_data;
    gint64 now = g_get_monotonic_time();

    if (ac->nearby_seen_us > 0 && now - ac->nearby_seen_us > NEARBY_TIMEOUT_MS * 1000)
        nearby_gone(ac);
    if (ac->case_seen_us > 0 && now - ac->case_seen_us > CASE_TIMEOUT_MS * 1000)
        case_gone(ac);

    /* Check before starting a scan, including when the daemon starts
     * mid-stream. A disconnected pair must remain discoverable even if
     * the application keeps playing or holds the HD input open. */
    if (ac->airpods_connected &&
        (ac->streaming || (ac->playing && ac->playing(ac->playing_data)))) {
        stop_connected_scan(ac);
        return G_SOURCE_CONTINUE;
    }

    /* Not more than one long scan per refresh period */
    gint64 retry_ms = ac->case_missed ? CASE_ABSENT_RETRY_MS : CASE_REFRESH_MS;
    bool case_burst = case_wanted(ac) && !case_fresh(ac) &&
                      (ac->case_burst_us == 0 ||
                       now - ac->case_burst_us >= retry_ms * 1000);

    /* Connected here: only the case is worth a scan. Otherwise the pods
     * every SCAN_INTERVAL_MS (half a tick early: timer jitter), at every
     * tick while the computer is in use */
    bool pods_due = !ac->airpods_connected &&
                    (now - ac->pods_burst_us >=
                         (SCAN_INTERVAL_MS - IN_USE_SCAN_INTERVAL_MS / 2) * (gint64)1000 ||
                     in_use(ac) || ac->recover_until_us > now);
    if (!pods_due && !case_burst)
        return G_SOURCE_CONTINUE;

    if (pods_due)
        ac->pods_burst_us = now;
    if (case_burst)
        ac->case_burst_us = now;
    ac->case_burst_active = case_burst;
    ble_scanner_start(ac->ble_scanner);
    if (ac->burst_timer_id > 0)
        g_source_remove(ac->burst_timer_id);
    ac->burst_timer_id = add_timeout(case_burst ? CASE_BURST_MS : SCAN_BURST_MS,
                                               burst_end_cb, ac);
    return G_SOURCE_CONTINUE;
}

/* Scan only when it can lead somewhere: keys known, AirPods not connected
 * to this computer (for their battery, and to connect them if the option
 * is on), or the case's battery */
static void update(AutoConnect *ac)
{
    bool watching_pods = ac->has_irk && !ac->airpods_connected;
    bool wanted = watching_pods || case_wanted(ac);

    if (wanted && ac->ble_scanner == NULL)
        ac->ble_scanner = ble_scanner_new(ac->adapter_path, ble_address_is_ours, on_ble_advert, ac);

    if (wanted && ac->scan_timer_id == 0 && ac->ble_scanner != NULL) {
        g_message("Watching for the AirPods nearby");
        scan_cycle_cb(ac);
        ac->scan_timer_id = add_timeout(IN_USE_SCAN_INTERVAL_MS, scan_cycle_cb, ac);
    } else if (!wanted && ac->scan_timer_id > 0) {
        g_source_remove(ac->scan_timer_id);
        ac->scan_timer_id = 0;
        if (ac->burst_timer_id > 0) {
            g_source_remove(ac->burst_timer_id);
            ac->burst_timer_id = 0;
        }
        ble_scanner_stop(ac->ble_scanner);
    }

    if (!watching_pods) {
        ac->playback_pending = false;
        ac->prev_in_ear_known = false;
        nearby_gone(ac);
    }
    if (!case_wanted(ac))
        case_gone(ac);
}

static void load_pair_options(AutoConnect *ac)
{
    DeviceProfile profile;
    ac->pro3_idle_08 = config_load_device_profile(ac->irk_address, &profile) && profile.pro3_idle_08;
}

AutoConnect *autoconnect_new(bool enabled, AutoConnectNearbyCallback nearby_callback,
                             AutoConnectCaseCallback case_callback, void *user_data)
{
    AutoConnect *ac = g_new0(AutoConnect, 1);
    ac->enabled = enabled;
    ac->nearby_callback = nearby_callback;
    ac->case_callback = case_callback;
    ac->nearby_user_data = user_data;
    ac->adapter_path = g_strdup(DEFAULT_ADAPTER_PATH);
    ac->has_irk = config_load_proximity_irk(&ac->irk_address, ac->irk);
    if (ac->has_irk) {
        load_pair_options(ac);
        ac->has_enc = config_load_proximity_enc(ac->irk_address, ac->enc);
    }
    return ac;
}

void autoconnect_start(AutoConnect *ac)
{
    /* At login a free, worn pair can already be in range. */
    ac->first_scan = ac->enabled && !ac->airpods_connected;
    ac->pods_seen_us = g_get_monotonic_time();
    update(ac);
}

void autoconnect_free(AutoConnect *ac)
{
    if (ac == NULL)
        return;

    cancel_recovery(ac);
    if (ac->scan_timer_id > 0)
        g_source_remove(ac->scan_timer_id);
    if (ac->burst_timer_id > 0)
        g_source_remove(ac->burst_timer_id);
    if (ac->playback_window_id > 0)
        g_source_remove(ac->playback_window_id);
    ble_scanner_free(ac->ble_scanner);
    g_free(ac->adapter_path);
    g_free(ac->irk_address);
    g_free(ac);
}

void autoconnect_set_enabled(AutoConnect *ac, bool enabled)
{
    ac->enabled = enabled;
    if (!enabled) {
        ac->first_scan = false;
        cancel_recovery(ac);
    }
    /* Turned off while waiting for the AirPods after playback started */
    if (!enabled && ac->playback_pending)
        end_playback_wait(ac);
    update(ac);
}

void autoconnect_set_airpods_connected(AutoConnect *ac, bool connected,
                                       const char *adapter_path)
{
    ac->airpods_connected = connected;
    ac->first_scan = false;
    if (!connected)
        ac->streaming = false;
    if (connected) {
        cancel_recovery(ac);
        stop_connected_scan(ac);
        /* The cooldown throttles failed attempts only. A short successful
         * session must not swallow the next playback or put-in event. */
        ac->last_attempt_us = 0;
        ac->playback_pending = false;
        if (ac->playback_window_id != 0)
            end_playback_wait(ac);
    }
    /* Just left: still in the ears if disconnected by hand */
    if (!connected)
        ac->pods_seen_us = g_get_monotonic_time();
    if (connected && adapter_path != NULL) {
        g_free(ac->adapter_path);
        ac->adapter_path = g_strdup(adapter_path);
    }
    update(ac);
}

void autoconnect_set_irk(AutoConnect *ac, const char *address, const uint8_t *irk)
{
    bool changed = !ac->has_irk || g_strcmp0(address, ac->irk_address) != 0 ||
                   memcmp(ac->irk, irk, sizeof(ac->irk)) != 0;
    if (!changed)
        return;

    cancel_recovery(ac);
    ac->advertised_model = 0;
    ac->last_recovery_us = ac->prior_recovery_us = 0;
    ac->last_mic_reset_us = 0;
    memcpy(ac->irk, irk, sizeof(ac->irk));
    ac->has_irk = true;
    ac->has_enc = false;   /* Belonged to the previous AirPods, if any */
    case_gone(ac);
    ac->case_burst_us = 0;
    ac->case_missed = false;
    g_free(ac->irk_address);
    ac->irk_address = g_strdup(address);
    load_pair_options(ac);
    config_save_proximity_irk(address, irk);
    ble_scanner_reset_filter(ac->ble_scanner);
    g_message("Stored the keys to recognize the AirPods nearby");
}

const char *autoconnect_get_address(AutoConnect *ac)
{
    return ac->has_irk ? ac->irk_address : NULL;
}

uint16_t autoconnect_model_hint(AutoConnect *ac, const char *address)
{
    if (!address || !ac->irk_address || g_ascii_strcasecmp(address, ac->irk_address) != 0)
        return 0;
    /* Restarting while already connected can precede any adverts.
     * The optional Pro 3 profile identifies this pair in that case.
     * Never use the hint to decide connection eligibility. */
    if (!ac->advertised_model && ac->pro3_idle_08)
        return AIRPODS_MODEL_PRO_3;
    return ac->advertised_model;
}

void autoconnect_set_model(AutoConnect *ac, uint16_t model)
{
    if (model == ac->model)
        return;
    g_message("AirPods model: 0x%04x (%s)", model, airpods_model_to_string((AirPodsModel)model));
    ac->model = model;
    /* A case address may have been rejected for the previous model */
    ble_scanner_reset_filter(ac->ble_scanner);
    update(ac);
}

void autoconnect_set_enc(AutoConnect *ac, const char *address, const uint8_t *enc)
{
    bool changed = !ac->has_enc || memcmp(ac->enc, enc, sizeof(ac->enc)) != 0;
    if (!changed)
        return;

    memcpy(ac->enc, enc, sizeof(ac->enc));
    ac->has_enc = true;
    config_save_proximity_enc(address, enc);
    /* The case's address may have been rejected without the key */
    ble_scanner_reset_filter(ac->ble_scanner);
    update(ac);
}
