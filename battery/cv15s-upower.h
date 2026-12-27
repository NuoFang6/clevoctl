/* Included only by the Linux supply battery backend of UPower 1.91.6. */
#include <sys/stat.h>
#include <time.h>
#include "cv15s-gauge.h"

static gboolean
cv_machine (GUdevDevice *native)
{
    g_autofree gchar *vendor = NULL, *model = NULL;
    return g_str_equal (g_udev_device_get_name (native), "BAT0") &&
           g_file_get_contents ("/sys/class/dmi/id/sys_vendor", &vendor, NULL, NULL) &&
           g_file_get_contents ("/sys/class/dmi/id/product_name", &model, NULL, NULL) &&
           g_str_equal (g_strstrip (vendor), "HASEE Computer") &&
           g_str_equal (g_strstrip (model), "CV15S");
}

static void
cv_report (UpDevice *device, UpBatteryValues *values, double design_v)
{
    CvGauge *g = g_object_get_data (G_OBJECT (device), "cv-gauge");
    const char *dir = up_device_get_state_dir_override (device);
    g_autofree char *path = g_build_filename (dir ? dir : "/var/lib/upower", "cv15s-reserve-v1", NULL);
    g_autofree char *online = NULL;
    int direction = 0;
    double watts = values->voltage * values->charge.rate;
    if (!g) {
        g_autofree char *saved = NULL;
        g = g_new0 (CvGauge, 1);
        g_object_set_data_full (G_OBJECT (device), "cv-gauge", g, g_free);
        if (g_file_get_contents (path, &saved, NULL, NULL)) {
            unsigned pct, energy;
            if (sscanf (saved, "%u %u", &pct, &energy) == 2 && pct <= energy && energy <= 1000000) {
                g->pct = pct / 10000.0;
                g->wh = energy * CV_WH / 1000000.0;
                g->valid = true;
            }
        }
    }
    if (g_file_get_contents ("/sys/class/power_supply/AC/online", &online, NULL, NULL)) {
        g_strstrip (online);
        if (g_str_equal (online, "0") && values->state == UP_DEVICE_STATE_DISCHARGING)
            direction = -1;
        if (g_str_equal (online, "1")) {
            if (values->state == UP_DEVICE_STATE_CHARGING) direction = 1;
            if (values->state == UP_DEVICE_STATE_FULLY_CHARGED) direction = 2;
        }
    }
    gboolean was_valid = g->valid;
    int previous = (int)g->pct;
    int old_energy_bucket = (int)(g->wh * 50 / CV_WH);
    int old_direction = g->direction;
    struct timespec ts;
    clock_gettime (CLOCK_BOOTTIME, &ts);
    if (!cv_update (g, ts.tv_sec + ts.tv_nsec / 1e9, values->voltage, watts, direction))
        return;
    if (direction == -1 && g->direction == -1 && was_valid &&
        ((previous > 5 && g->pct < 6) || (previous > 2 && g->pct < 3)))
        g_message ("CV15S %d%% -> %d%%: %s, %.3f V, %.1f W, filtered V80 %.3f V",
                   previous, (int)g->pct, g->reason, g->last_v, g->last_watts, g->trend.fast_v);
    /* eco.rs rejects snapshots older than 300 s. Even a latched 6% can
     * stay unchanged longer than that. Renew only on live low-pack samples. */
    gboolean renew = FALSE;
    if (g->direction == -1 && g->pct < 26 && g->last_watts > 0) {
        struct stat st;
        time_t now = time (NULL);
        renew = stat (path, &st) != 0 || st.st_mtime > now || now - st.st_mtime >= 240;
    }
    if (renew || !was_valid || previous != (int)g->pct || direction != old_direction ||
        (int)(g->wh * 50 / CV_WH) != old_energy_bucket) {
        g_autofree char *data = g_strdup_printf ("%u %u\n", (unsigned)(g->pct * 10000),
                                                (unsigned)(g->wh * 1000000 / CV_WH));
        g_autoptr(GError) error = NULL;
        if (!g_file_set_contents (path, data, -1, &error))
            g_warning ("CV15S gauge: %s", error->message);
    }
    values->percentage = floor (g->pct);
    values->charge.cur = CV_WH * values->percentage / (100 * design_v);
    values->charge.rate = isfinite (watts) && watts >= 0 && watts <= 250 ? watts / design_v : 0;
    values->cv_reserve = TRUE;
    values->cv_seconds = g->seconds;
}
