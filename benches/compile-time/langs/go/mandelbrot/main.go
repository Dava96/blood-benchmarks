package main
import "fmt"
func main() {
	const size = 2000
	inv := 2.0 / float64(size)
	var h uint64 = 14695981039346656037
	var inside uint64
	for y := 0; y < size; y++ {
		ci := float64(y)*inv - 1.0
		for x := 0; x < size; x++ {
			cr := float64(x)*inv - 1.5
			var zr, zi float64
			var ok uint64 = 1
			for i := 0; i < 50; i++ {
				tr := zr*zr - zi*zi + cr
				ti := 2.0*zr*zi + ci
				zr, zi = tr, ti
				if zr*zr+zi*zi > 4.0 { ok = 0; break }
			}
			inside += ok
			h ^= ok
			h *= 1099511628211
		}
	}
	fmt.Println(inside, h)
}