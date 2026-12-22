#include <stdio.h>
#include <math.h>
typedef struct { double x, y, z, vx, vy, vz, mass; } Body;
static double energy(const Body *b) {
    double e = 0.0;
    for (int i = 0; i < 5; i++) {
        e += 0.5 * b[i].mass * (b[i].vx*b[i].vx + b[i].vy*b[i].vy + b[i].vz*b[i].vz);
        for (int j = i + 1; j < 5; j++) {
            double dx = b[i].x - b[j].x, dy = b[i].y - b[j].y, dz = b[i].z - b[j].z;
            e -= (b[i].mass * b[j].mass) / sqrt(dx*dx + dy*dy + dz*dz);
        }
    }
    return e;
}
int main(void) {
    const double PI = 3.141592653589793;
    const double SM = 4.0 * PI * PI;
    const double DPY = 365.24;
    Body b[5] = {
        {0, 0, 0, 0, 0, 0, SM},
        {4.84143144246472090e+00, -1.16032004402742839e+00, -1.03622044471123109e-01, 1.66007664274403694e-03*DPY, 7.69901118419740425e-03*DPY, -6.90460016972063023e-05*DPY, 9.54791938424326609e-04*SM},
        {8.34336671824457987e+00, 4.12479856412430479e+00, -4.03523417114321381e-01, -2.76742510726862411e-03*DPY, 4.99852801234917238e-03*DPY, 2.30417297573763929e-05*DPY, 2.85885980666130812e-04*SM},
        {1.28943695621391310e+01, -1.51111514016986312e+01, -2.23307578892655734e-01, 2.96460137564761618e-03*DPY, 2.37847173959480950e-03*DPY, -2.96589568540237556e-05*DPY, 4.36624404335156298e-05*SM},
        {1.53796971148509165e+01, -2.59193146099879641e+01, 1.79258772950371181e-01, 2.68067772490389322e-03*DPY, 1.62824170038242295e-03*DPY, -9.51592254519715870e-05*DPY, 5.15138902046611451e-05*SM},
    };
    double px=0, py=0, pz=0;
    for (int i = 0; i < 5; i++) { px += b[i].vx*b[i].mass; py += b[i].vy*b[i].mass; pz += b[i].vz*b[i].mass; }
    b[0].vx = -px/SM; b[0].vy = -py/SM; b[0].vz = -pz/SM;
    double e0 = energy(b);
    for (int step = 0; step < 5000000; step++) {
        for (int i = 0; i < 5; i++) {
            for (int j = i + 1; j < 5; j++) {
                double dx = b[i].x - b[j].x, dy = b[i].y - b[j].y, dz = b[i].z - b[j].z;
                double d2 = dx*dx + dy*dy + dz*dz;
                double mag = 0.01 / (d2 * sqrt(d2));
                double mjm = b[j].mass * mag, mim = b[i].mass * mag;
                b[i].vx -= dx*mjm; b[i].vy -= dy*mjm; b[i].vz -= dz*mjm;
                b[j].vx += dx*mim; b[j].vy += dy*mim; b[j].vz += dz*mim;
            }
        }
        for (int i = 0; i < 5; i++) { b[i].x += 0.01*b[i].vx; b[i].y += 0.01*b[i].vy; b[i].z += 0.01*b[i].vz; }
    }
    double e1 = energy(b);
    long long i0 = llround(e0 * 1e9), i1 = llround(e1 * 1e9);
    printf("%lld %lld\n", i0, i1);
    return 0;
}