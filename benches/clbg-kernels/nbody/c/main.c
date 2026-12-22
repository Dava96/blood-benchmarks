#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define PI 3.141592653589793
#define SOLAR_MASS (4.0 * PI * PI)
#define DAYS_PER_YEAR 365.24

typedef struct {
    double x[5];
    double y[5];
    double z[5];
    double vx[5];
    double vy[5];
    double vz[5];
    double mass[5];
} System;

static void offset_momentum(System *s) {
    double px = 0.0, py = 0.0, pz = 0.0;
    for (int i = 0; i < 5; i++) {
        px += s->vx[i] * s->mass[i];
        py += s->vy[i] * s->mass[i];
        pz += s->vz[i] * s->mass[i];
    }
    s->vx[0] = -px / SOLAR_MASS;
    s->vy[0] = -py / SOLAR_MASS;
    s->vz[0] = -pz / SOLAR_MASS;
}

static double energy(const System *s) {
    double e = 0.0;
    for (int i = 0; i < 5; i++) {
        e += 0.5 * s->mass[i] * (s->vx[i] * s->vx[i] + s->vy[i] * s->vy[i] + s->vz[i] * s->vz[i]);
        for (int j = i + 1; j < 5; j++) {
            double dx = s->x[i] - s->x[j];
            double dy = s->y[i] - s->y[j];
            double dz = s->z[i] - s->z[j];
            double dist = sqrt(dx * dx + dy * dy + dz * dz);
            e -= (s->mass[i] * s->mass[j]) / dist;
        }
    }
    return e;
}

static void advance_steps(System *s, uint64_t n, double dt) {
    double x[5], y[5], z[5], vx[5], vy[5], vz[5], mass[5];
    for (int i = 0; i < 5; i++) {
        x[i] = s->x[i];
        y[i] = s->y[i];
        z[i] = s->z[i];
        vx[i] = s->vx[i];
        vy[i] = s->vy[i];
        vz[i] = s->vz[i];
        mass[i] = s->mass[i];
    }
    for (uint64_t step = 0; step < n; step++) {
        for (int i = 0; i < 5; i++) {
            double xi = x[i];
            double yi = y[i];
            double zi = z[i];
            double mi = mass[i];
            for (int j = i + 1; j < 5; j++) {
                double dx = xi - x[j];
                double dy = yi - y[j];
                double dz = zi - z[j];
                double dsquared = dx * dx + dy * dy + dz * dz;
                double distance = sqrt(dsquared);
                double mag = dt / (dsquared * distance);
                double mjm = mass[j] * mag;
                double mim = mi * mag;
                vx[i] -= dx * mjm;
                vy[i] -= dy * mjm;
                vz[i] -= dz * mjm;
                vx[j] += dx * mim;
                vy[j] += dy * mim;
                vz[j] += dz * mim;
            }
        }
        for (int i = 0; i < 5; i++) {
            x[i] += dt * vx[i];
            y[i] += dt * vy[i];
            z[i] += dt * vz[i];
        }
    }
    for (int i = 0; i < 5; i++) {
        s->x[i] = x[i];
        s->y[i] = y[i];
        s->z[i] = z[i];
        s->vx[i] = vx[i];
        s->vy[i] = vy[i];
        s->vz[i] = vz[i];
    }
}

int main(int argc, char **argv) {
    uint64_t n = (argc > 1) ? strtoull(argv[1], NULL, 10) : 5000000ULL;
    System s = {
        {
            0.0,
            4.84143144246472090e+00,
            8.34336671824457987e+00,
            1.28943695621391310e+01,
            1.53796971148509165e+01
        },
        {
            0.0,
            -1.16032004402742839e+00,
            4.12479856412430479e+00,
            -1.51111514016986312e+01,
            -2.59193146099879641e+01
        },
        {
            0.0,
            -1.03622044471123109e-01,
            -4.03523417114321381e-01,
            -2.23307578892655734e-01,
            1.79258772950371181e-01
        },
        {
            0.0,
            1.66007664274403694e-03 * DAYS_PER_YEAR,
            -2.76742510726862411e-03 * DAYS_PER_YEAR,
            2.96460137564761618e-03 * DAYS_PER_YEAR,
            2.68067772490389322e-03 * DAYS_PER_YEAR
        },
        {
            0.0,
            7.69901118419740425e-03 * DAYS_PER_YEAR,
            4.99852801234917238e-03 * DAYS_PER_YEAR,
            2.37847173959480950e-03 * DAYS_PER_YEAR,
            1.62824170038242295e-03 * DAYS_PER_YEAR
        },
        {
            0.0,
            -6.90460016972063023e-05 * DAYS_PER_YEAR,
            2.30417297573763929e-05 * DAYS_PER_YEAR,
            -2.96589568540237556e-05 * DAYS_PER_YEAR,
            -9.51592254519715870e-05 * DAYS_PER_YEAR
        },
        {
            SOLAR_MASS,
            9.54791938424326609e-04 * SOLAR_MASS,
            2.85885980666130812e-04 * SOLAR_MASS,
            4.36624404335156298e-05 * SOLAR_MASS,
            5.15138902046611451e-05 * SOLAR_MASS
        }
    };
    offset_momentum(&s);
    printf("%.9f\n", energy(&s));
    advance_steps(&s, n, 0.01);
    printf("%.9f\n", energy(&s));
    return 0;
}