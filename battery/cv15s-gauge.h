/* CV15S: keep measured energy separate from the reserve exposed to UPower. */
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stddef.h>

#define CV_WH 66.6
#define CV_EFFICIENCY 0.90
#define CV_STEP_W 80.0
#define CV_SAG 0.018
#define CV_STOP_V 13.4
/* The two learning runs reach ~13.50 V at 80 W after 53 Wh.
 * Keep the physical tail for charge tracking, not as desktop runtime. */
#define CV_WINDOW_WH 53.0
#define CV_NORMAL_MIN 6.0
#define CV_TAIL_WH (CV_WH - CV_WINDOW_WH)
#define CV_NOISE_V 0.10
/* Snapshot allocation alone ranged from 14 to 75 s. Keep the larger budget. */
#define CV_KDE_SECONDS (60 + 100)
#define CV_ACTION_SECONDS (20 + 25)

typedef struct {
    double age, step, volts;
} CvPoint;

typedef struct {
    double fast_w, slow_w, fast_v, slow_v, age;
    double steps[5], low_seconds;
    double bias, baseline, span, loss, terminal_reserve;
    CvPoint history[24];
    int next, length;
    int count, cursor, low_steps;
} CvTrend;

typedef struct {
    double pct, wh, last_time, last_watts, last_v;
    CvTrend trend;
    int direction, seconds;
    bool valid;
    const char *reason;
} CvGauge;

static double cv_interpolate(double v, const double curve[][2], unsigned n)
{
    if (v <= curve[0][0]) return curve[0][1];
    for (unsigned i = 1; i < n; i++) {
        const double *a = curve[i - 1], *b = curve[i];
        if (v <= b[0]) return a[1] + (v - a[0]) * (b[1] - a[1]) / (b[0] - a[0]);
    }
    return curve[n - 1][1];
}

/* Forward model: Wh delivered since full -> voltage under an 80 W step.
 * Mean of the two runs' 15 s medians in 4 Wh bins. See investigation. */
static const double cv_loaded[] = {
    15.83, 15.71, 15.51, 15.26, 15.03, 14.80, 14.58, 14.40,
    14.21, 14.04, 13.91, 13.80, 13.70, 13.58, 13.47, 13.33
};

static double cv_burst(double v, double w)
{
    return v - CV_SAG * fmax(0, CV_STEP_W - w);
}

/* The last six displayed points are action levels. Normal progress is
 * measured in Wh to Critical. If starting below the reserve on AC, map
 * the physical tail continuously rather than showing zero while charging. */
static double cv_percent(double wh)
{
    if (wh < CV_TAIL_WH) return CV_NORMAL_MIN * wh / CV_TAIL_WH;
    return CV_NORMAL_MIN + (100 - CV_NORMAL_MIN) * (wh - CV_TAIL_WH) / CV_WINDOW_WH;
}

/* Reference stored Wh at a given load-normalized voltage. */
static double cv_reference_wh(double step)
{
    for (unsigned i = 1; i < sizeof cv_loaded / sizeof *cv_loaded; i++) {
        if (step >= cv_loaded[i]) {
            double fraction = (cv_loaded[i - 1] - step) / (cv_loaded[i - 1] - cv_loaded[i]);
            double used = i == 1 ? 2 * fraction : 4 * i - 6 + 4 * fraction;
            return CV_WH - fmax(0, used);
        }
    }
    return CV_WH - 58;  /* End of the calibrated voltage curve. */
}

/* Energy is propagated only by power integration. A slowly changing pack
 * offset (Wh scale) and the present deviation (time scale) are observed
 * in volts, so normal voltage scatter cannot reset the inventory. */
static void cv_observe(CvGauge *g, double dt, double spent, double step)
{
    CvTrend *t = &g->trend;
    double used = CV_WH - g->wh;
    int i = (int)((used + 2) / 4);
    if (i + 1 >= (int)(sizeof cv_loaded / sizeof *cv_loaded)) return;
    double slope = (cv_loaded[i] - cv_loaded[i + 1]) / (i ? 4 : 2);
    double predicted = cv_loaded[i] - slope * (used - (i ? 4 * i - 2 : 0));
    double innovation = step - predicted - t->bias;
    t->bias += fmin(CV_NOISE_V, fmax(-CV_NOISE_V, innovation)) * -expm1(-dt / 60);
    t->span += spent;
    t->baseline += (t->bias - t->baseline) * spent / (8 + t->span);

    /* A negative baseline can be capacity loss. Never explain it away
     * as a better pack. Shrink small deviations by their signal-to-noise
     * ratio (four 15 s windows per minute), then invert the local curve. */
    double sag = fmax(0, fmax(0, t->baseline) - t->bias);
    double noise = CV_NOISE_V / 2;
    double confidence = sag * sag / (sag * sag + noise * noise);
    /* Under a linear drift, the running mean represents the midpoint.
     * Project only over the next two bins, never beyond the remaining Wh
     * or further than the observation span. A stationary offset has no drift. */
    double horizon = fmin(8, fmax(0, g->wh - CV_TAIL_WH));
    double drift = fmax(0, t->baseline - t->bias) * fmin(1, 2 * horizon / (8 + t->span));
    double loaded = predicted - confidence * (sag + confidence * drift);
    t->loss = fmax(0, g->wh - cv_reference_wh(loaded));
}

static double cv_measured(double v)
{
    static const double curve[][2] = {
        {CV_STOP_V, 0}, {13.8, 2}, {14.0, 5}, {14.2, 10}, {14.4, 25},
        {14.8, 50}, {15.6, 75}, {16.75, 100}
    };
    return v <= CV_STOP_V ? 0 : fmax(1, cv_interpolate(v, curve, sizeof curve / sizeof *curve));
}

/* Cold start and charging anchor: reverse-integrated 12/18 session. */
static double cv_charge_start(double v, double w)
{
    static const double curve[][2] = {
        {16.0, 0}, {16.091, 7.5}, {16.225, 18}, {16.271, 28.5}, {16.345, 39.2},
        {16.530, 49.9}, {16.818, 60.7}, {17.191, 71.8}, {17.35, 77.3}
    };
    if (v >= 17.35 && w >= 5 && w <= 47)
        return fmin(v < 17.5 ? 87 : 99, 100 - 0.55 * (w - 5.2));
    return cv_interpolate(v, curve, sizeof curve / sizeof *curve);
}

/* Median predicted terminal voltage, not the minimum of five unrelated peaks. */
static double cv_step(CvTrend *t, double v, double w)
{
    t->steps[t->cursor] = cv_burst(v, w);
    if (t->steps[t->cursor] <= 13.50) {
        if (t->low_steps < 3) t->low_steps++;
    } else {
        t->low_steps = 0;
    }
    t->cursor = (t->cursor + 1) % 5;
    if (t->count < 5) t->count++;
    double ordered[5] = {0};
    for (int i = 0; i < t->count; i++) {
        int j = i;
        while (j && ordered[j - 1] > t->steps[i]) {
            ordered[j] = ordered[j - 1];
            j--;
        }
        ordered[j] = t->steps[i];
    }
    return ordered[t->count / 2];
}

/* Time-based filters: repeated events and changes of polling rate must not
 * increase the weight of a sample. The two filters lag a ramp by ~40 s apart. */
static void cv_trend(CvTrend *t, double dt, double w, double v)
{
    if (dt == 0) {
        t->fast_w = t->slow_w = w;
        t->fast_v = t->slow_v = v;
        return;
    }
    double fast = -expm1(-dt / 12), slow = -expm1(-dt / 52);
    t->fast_w += fast * (w - t->fast_w);
    t->slow_w += slow * (w - t->slow_w);
    t->fast_v += fast * (v - t->fast_v);
    t->slow_v += slow * (v - t->slow_v);
    t->age += dt;
}

/* Rolling, non-overlapping intervals instead of arbitrary 10 s checkpoints.
 * A power release can lower V80 while the real terminal voltage recovers.
 * Only extrapolate a decline corroborated by both signals. */
static double cv_runway(CvTrend *t, double step, double v)
{
    const int size = sizeof t->history / sizeof *t->history;
    const CvPoint *mid = NULL, *old = NULL;
    int last = (t->next + size - 1) % size;
    if (!t->length || floor(t->history[last].age) != floor(t->age)) {
        last = t->next;
        t->next = (last + 1) % size;
        if (t->length < size) t->length++;
    }
    t->history[last] = (CvPoint){t->age, step, v};
    if (step >= 13.9 || t->age < 20) return INFINITY;
    for (int i = 1; i < t->length; i++) {
        const CvPoint *p = &t->history[(last + size - i) % size];
        if (!mid && t->age - p->age >= 10) mid = p;
        else if (mid && mid->age - p->age >= 10) {
            old = p;
            break;
        }
    }
    if (!old || t->age - mid->age > 20 || mid->age - old->age > 20) return INFINITY;
    double recent = fmin(mid->step - step, mid->volts - v) / (t->age - mid->age);
    double prior = fmin(old->step - mid->step, old->volts - mid->volts) / (mid->age - old->age);
    double lag = 52 * -expm1(-t->age / 52) - 12 * -expm1(-t->age / 12);
    double rate = fmin(fmin(recent, prior), (t->slow_v - t->fast_v) / lag);
    /* Median and 12 s filter lag a sustained ramp by about 14 s. */
    return rate > 0.0001 ? (fmax(t->fast_v, step) - CV_STOP_V) / rate - 14 : INFINITY;
}

/* Voltage safety is independent of the energy observer. A protection
 * event can reduce the display immediately but never rewrites stored Wh. */
static double cv_protection(CvGauge *g, double v, double step)
{
    CvTrend *t = &g->trend;
    g->reason = "terminal";
    if (v <= 13.8) return cv_measured(v);
    if (t->count < 3) return t->low_seconds >= 2 ? 5 : 100;
    double runway = cv_runway(t, step, v);
    if (t->low_steps >= 3 || (t->count == 5 && t->fast_v <= 13.5)) {
        g->reason = "burst";
        if (fmin(step, t->fast_v) <= CV_STOP_V) return 2;
        if (runway > CV_ACTION_SECONDS) return 5;
    }
    if (runway <= CV_KDE_SECONDS) {
        g->reason = "runway";
        return runway <= CV_ACTION_SECONDS ? 2 : 5;
    }
    return t->low_seconds >= 2 ? 5 : 100;
}

/* At sustained loads above ~52 W, 14 V at the terminals can bind before
 * V80 reaches 13.5 V. Use the third-lowest second in the trend window:
 * a single dip spanning two readings must not set the usable budget.
 * Equal voltage headroom maps to equal Wh on the calibrated tail. */
static double cv_terminal_budget(CvTrend *t, double dt, double remaining)
{
    double low[3] = {INFINITY, INFINITY, INFINITY};
    for (int i = 0; i < t->length; i++) {
        const CvPoint *p = &t->history[i];
        if (t->age - p->age > 20) continue;
        double v = p->volts;
        for (int j = 0; j < 3; j++) {
            if (v >= low[j]) continue;
            double next = low[j];
            low[j] = v;
            v = next;
        }
    }
    double reserve = 0;
    if (isfinite(low[2])) {
        double budget = cv_reference_wh(13.5 + (low[2] - 14.0)) - CV_TAIL_WH;
        reserve = fmax(0, remaining - fmax(0, budget));
    }
    /* Only reserve the shortfall not already captured by the Wh observer. */
    t->terminal_reserve += (reserve - t->terminal_reserve) * -expm1(-dt / 20);
    return fmax(0, remaining - t->terminal_reserve);
}

static double cv_discharge(CvGauge *g, double dt, double v, double w, double spent)
{
    CvTrend *t = &g->trend;
    double limit;
    if (w > 0) {
        double step = cv_step(t, v, w);
        cv_trend(t, dt, w, step);
        if (t->count < 5) t->fast_v = t->slow_v = step;
        t->low_seconds = v <= 14 && g->last_v <= 14 ? t->low_seconds + dt : 0;
        if (t->count >= 5) cv_observe(g, dt, spent, step);
        limit = cv_protection(g, v, step);
    } else {
        g->reason = "terminal";
        limit = v <= 14 ? cv_measured(v) : 100;
    }
    /* A recovery can release reserve, but cannot refund more than half
     * the work just done. Otherwise monotonic display sticks for minutes
     * after unloading. Action levels remain independent of the integral. */
    double points_per_wh = (100 - CV_NORMAL_MIN) / CV_WINDOW_WH;
    double inventory = fmax(0, g->wh - CV_TAIL_WH);
    double remaining = fmin(inventory - t->loss, cv_terminal_budget(t, dt, inventory));
    double previous = (g->pct - CV_NORMAL_MIN) / points_per_wh;
    remaining = fmax(0, fmin(remaining, previous - spent / 2));
    g->pct = fmin(g->pct, fmin(CV_NORMAL_MIN + remaining * points_per_wh, limit));
    if (t->age < 30 || g->pct < CV_NORMAL_MIN + 1) return 0;
    double watts = fmax(t->fast_w, (t->fast_w + t->slow_w) / 2);
    return 3600 * remaining / watts;
}

static double cv_charge(CvGauge *g, double dt, double v, double w, double delta)
{
    CvTrend *t = &g->trend;
    cv_trend(t, dt, w, v);
    /* High-voltage taper observed on this pack: ~46 W at 77%, then
     * ~5.2 W at termination. Never infer full from low current alone. */
    bool taper = t->age >= 45 && t->fast_v >= 17.35 && t->fast_w >= 5 &&
                 t->fast_w <= 47 && t->fast_w <= t->slow_w + 1;
    bool constant_current = t->age >= 45 && t->fast_v >= 16 && t->fast_v < 17.35 &&
                            t->fast_w >= 44 && t->fast_w <= 52 && fabs(t->fast_w - t->slow_w) < 2;
    if (taper || constant_current) {
        double anchor = CV_WH * cv_charge_start(t->fast_v, t->fast_w) / 100;
        /* A mismatched charge curve must not erase the measured input.
         * g->wh already includes delta, so keep at least half of it. */
        double correction = (anchor - g->wh) * -expm1(-dt / (taper ? 180 : 600));
        g->wh += fmax(-delta / 2, correction);
    }
    g->wh = fmin(CV_WH, g->wh);
    /* Same usable window on either side of an AC transition. Recover any
     * safety override gradually, at most twice the actual charging rate. */
    double recovered = fmin(cv_percent(g->wh), g->pct + 2 * (100 - CV_NORMAL_MIN) * delta / CV_WINDOW_WH);
    g->pct = fmax(g->pct, fmin(99, recovered));
    if (t->age < 30 || t->fast_w < 1) return 0;
    double watts = fmax(1, t->fast_w + 0.5 * (t->fast_w - t->slow_w));
    /* A temporary rise in charging power is not negative taper. Keep the
     * high-voltage ETA on one curve, independently of anchor eligibility. */
    if (t->fast_v < 17.35 || t->fast_w < 5 || t->fast_w > 47) {
        /* Below the taper voltage a stale high inventory cannot imply
         * that the entire constant-voltage phase has already elapsed. */
        double target = 100 * g->wh / CV_WH;
        if (t->fast_v < 17.35) target = fmin(target, 77);
        double linear = 36 * CV_WH * (100 - target) / (CV_EFFICIENCY * watts);
        /* Do not extrapolate constant-current charging through the taper. */
        double tail = 3300 * fmin(1, (100 - target) / 23);
        return fmax(linear, tail + 36 * CV_WH * fmax(0, 77 - target) /
                                   (CV_EFFICIENCY * watts));
    }
    /* Near constant voltage the charging power decays approximately
     * exponentially. Blend the measured decay with the recorded tail. */
    double decay = fmax(0.00067, log(t->slow_w / t->fast_w) / 40);
    double rate = fmin(0.0012, (decay + 2 * 0.00067) / 3);
    return log(t->fast_w / 5.2) / rate;
}

/* direction: -1 discharging, 1 charging, 0 idle, 2 reported full. */
static bool cv_update(CvGauge *g, double now, double v, double w, int direction)
{
    double dt = now - g->last_time;
    if (g->valid && dt == 0 && direction == g->direction && w == g->last_watts && v == g->last_v)
        return g->valid;
    g->seconds = 0;
    if (!isfinite(now) || !isfinite(v) || v < 9 || v > 18) {
        g->direction = 0;
        g->trend = (CvTrend){0};
        return g->valid;
    }
    bool power = isfinite(w) && w >= 0 && w <= 250;
    if (!power) w = 0;
    if (!g->valid) {
        if (direction == -1 && w > 0) {
            g->wh = cv_reference_wh(cv_burst(v, w));
            g->pct = cv_percent(fmax(CV_TAIL_WH, g->wh));
        } else {
            double initial = direction == 1 ? cv_charge_start(v, w) : cv_measured(v);
            g->wh = initial * CV_WH / 100;
            g->pct = cv_percent(g->wh);
        }
        g->valid = true;
    }
    if (direction != g->direction || dt <= 0 || dt > 35 || w == 0 || g->last_watts == 0) {
        g->trend = (CvTrend){0};
        dt = 0;
    }
    double delta = (w + g->last_watts) * dt / 7200;
    double seconds = 0;
    if (direction == 2 && power && w < 1 && v >= 17.0) {
        g->wh = CV_WH;
        g->pct = 100;
    } else if (direction == 1 && w > 0) {
        delta *= CV_EFFICIENCY;
        g->wh += delta;
        seconds = cv_charge(g, dt, v, w, delta);
    } else if (direction == -1) {
        g->wh = fmax(fmin(g->wh, CV_WH * CV_NORMAL_MIN / 100), g->wh - delta);
        seconds = cv_discharge(g, dt, v, w, delta);
    }
    if (g->pct >= 1 && seconds > 0 && seconds < 86400) g->seconds = (int)fmax(1, seconds);
    g->direction = direction;
    g->last_time = now;
    g->last_watts = w;
    g->last_v = v;
    return true;
}
