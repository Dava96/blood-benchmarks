package main
import ("fmt"; "math")
type Body struct { x, y, z, vx, vy, vz, mass float64 }
func energy(b *[5]Body) float64 {
	e := 0.0
	for i := 0; i < 5; i++ {
		e += 0.5 * b[i].mass * (b[i].vx*b[i].vx + b[i].vy*b[i].vy + b[i].vz*b[i].vz)
		for j := i + 1; j < 5; j++ {
			dx, dy, dz := b[i].x-b[j].x, b[i].y-b[j].y, b[i].z-b[j].z
			e -= (b[i].mass * b[j].mass) / math.Sqrt(dx*dx+dy*dy+dz*dz)
		}
	}
	return e
}
func main() {
	const pi = 3.141592653589793
	const sm = 4.0 * pi * pi
	const dpy = 365.24
	b := [5]Body{
		{0, 0, 0, 0, 0, 0, sm},
		{4.84143144246472090e+00, -1.16032004402742839e+00, -1.03622044471123109e-01, 1.66007664274403694e-03 * dpy, 7.69901118419740425e-03 * dpy, -6.90460016972063023e-05 * dpy, 9.54791938424326609e-04 * sm},
		{8.34336671824457987e+00, 4.12479856412430479e+00, -4.03523417114321381e-01, -2.76742510726862411e-03 * dpy, 4.99852801234917238e-03 * dpy, 2.30417297573763929e-05 * dpy, 2.85885980666130812e-04 * sm},
		{1.28943695621391310e+01, -1.51111514016986312e+01, -2.23307578892655734e-01, 2.96460137564761618e-03 * dpy, 2.37847173959480950e-03 * dpy, -2.96589568540237556e-05 * dpy, 4.36624404335156298e-05 * sm},
		{1.53796971148509165e+01, -2.59193146099879641e+01, 1.79258772950371181e-01, 2.68067772490389322e-03 * dpy, 1.62824170038242295e-03 * dpy, -9.51592254519715870e-05 * dpy, 5.15138902046611451e-05 * sm},
	}
	var px, py, pz float64
	for i := 0; i < 5; i++ { px += b[i].vx * b[i].mass; py += b[i].vy * b[i].mass; pz += b[i].vz * b[i].mass }
	b[0].vx, b[0].vy, b[0].vz = -px/sm, -py/sm, -pz/sm
	e0 := energy(&b)
	for step := 0; step < 5000000; step++ {
		for i := 0; i < 5; i++ {
			for j := i + 1; j < 5; j++ {
				dx, dy, dz := b[i].x-b[j].x, b[i].y-b[j].y, b[i].z-b[j].z
				d2 := dx*dx + dy*dy + dz*dz
				mag := 0.01 / (d2 * math.Sqrt(d2))
				mjm, mim := b[j].mass*mag, b[i].mass*mag
				b[i].vx -= dx * mjm; b[i].vy -= dy * mjm; b[i].vz -= dz * mjm
				b[j].vx += dx * mim; b[j].vy += dy * mim; b[j].vz += dz * mim
			}
		}
		for i := 0; i < 5; i++ { b[i].x += 0.01 * b[i].vx; b[i].y += 0.01 * b[i].vy; b[i].z += 0.01 * b[i].vz }
	}
	e1 := energy(&b)
	fmt.Println(int64(math.Round(e0*1e9)), int64(math.Round(e1*1e9)))
}