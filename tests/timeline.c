/*
 * The timeline of the C API, the end to end tests run it, it needs no server.
 * It prints "ok" and returns 0, or the check that failed and returns 1.
 */
#include <ansekai/ansekai.h>

#include <math.h>
#include <stdio.h>

static int check(int ok, const char *what)
{
    if (!ok)
    {
        printf("FAILED %s\n", what);
    }

    return ok;
}

static int near(double a, double b)
{
    return fabs(a - b) < 1e-9;
}

int main(void)
{
    double out[3] = {0};
    ansekai_timeline *line = ansekai_timeline_create(3, 1.0);

    if (!check(line != NULL, "create") || !check(ansekai_timeline_sample(line, 10, 0, out) == 0, "nothing to sample yet"))
    {
        return 1;
    }

    /* x, z and a yaw, the snapshots come out of order */
    double first[3] = {0, 0, 3.0};
    double second[3] = {10, 4, -3.0};

    ansekai_timeline_push(line, 101.0, second);
    ansekai_timeline_push(line, 100.0, first);

    if (!check(ansekai_timeline_sample(line, 100.25, 0, out) && near(out[0], 2.5) && near(out[1], 1.0), "a quarter of the way"))
    {
        return 1;
    }

    /* From 3 to -3 radians the short way goes across pi, not through zero */
    ansekai_timeline_sample(line, 100.5, 1u << 2, out);

    if (!check(fabs(fabs(out[2]) - 3.14159265358979) < 1e-6, "an angle turns the short way"))
    {
        return 1;
    }

    ansekai_timeline_sample(line, 100.5, 0, out);

    if (!check(near(out[2], 0.0), "a plain number goes straight"))
    {
        return 1;
    }

    /* Before the first and after the last the sides are those */
    ansekai_timeline_sample(line, 50, 0, out);

    if (!check(near(out[0], 0) && near(out[1], 0), "before the first"))
    {
        return 1;
    }

    ansekai_timeline_sample(line, 500, 0, out);

    if (!check(near(out[0], 10) && near(out[1], 4), "after the last"))
    {
        return 1;
    }

    /* Snapshots older than a second behind the newest go, the two newest always stay */
    double later[3] = {20, 8, 0};

    ansekai_timeline_push(line, 103.0, later);
    ansekai_timeline_sample(line, 100.0, 0, out);

    if (!check(near(out[0], 10), "old snapshots go"))
    {
        return 1;
    }

    ansekai_timeline_clear(line);

    if (!check(ansekai_timeline_sample(line, 103, 0, out) == 0, "clear"))
    {
        return 1;
    }

    ansekai_timeline_destroy(line);
    printf("ok\n");
    return 0;
}
