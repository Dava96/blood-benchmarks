package main
import "fmt"
func main() {
	const N = 10000000
	isComp := make([]byte, N+1)
	for i := 2; i*i <= N; i++ {
		if isComp[i] == 0 {
			for j := i * i; j <= N; j += i { isComp[j] = 1 }
		}
	}
	var count, sum uint64
	for i := 2; i <= N; i++ {
		if isComp[i] == 0 { count++; sum += uint64(i) }
	}
	fmt.Println(count, sum)
}