#include "cv15s-gauge.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    CvGauge g = {0};
    double t, v, w;
    int direction;
    while (scanf("%lf%lf%lf%d", &t, &v, &w, &direction) == 4) {
        double before = g.pct;
        bool valid = g.valid;
        assert(cv_update(&g, t, v, w, direction));
        assert(g.pct >= 0 && g.pct <= 100);
        assert(!valid || direction != -1 || g.pct <= before);
        assert(g.pct * CV_WH <= 100 * g.wh + 1e-9 && g.wh <= CV_WH);
        printf("%.4f %.4f %d\n", g.pct, 100 * g.wh / CV_WH, g.seconds);
    }
    return 0;
}
