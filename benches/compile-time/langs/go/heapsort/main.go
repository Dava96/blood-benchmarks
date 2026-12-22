package main
import "fmt"
func siftDown(a []uint64, start, end int) {
	root := start
	for root*2+1 <= end {
		child := root*2 + 1
		sw := root
		if a[sw] < a[child] { sw = child }
		if child+1 <= end && a[sw] < a[child+1] { sw = child + 1 }
		if sw == root { return }
		a[root], a[sw] = a[sw], a[root]
		root = sw
	}
}
func main() {
	const N = 500000
	a := make([]uint64, N)
	var s uint64 = 0x9e3779b97f4a7c15
	for i := 0; i < N; i++ { s ^= s << 13; s ^= s >> 7; s ^= s << 17; a[i] = s }
	for i := N / 2; i > 0; i-- { siftDown(a, i-1, N-1) }
	for end := N - 1; end > 0; end-- { a[end], a[0] = a[0], a[end]; siftDown(a, 0, end-1) }
	var h uint64 = 14695981039346656037
	for _, v := range a { h ^= v; h *= 1099511628211 }
	fmt.Println(h)
}