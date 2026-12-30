package main

import (
	"bytes"
	"fmt"
	"io"
	"net"
	"os"
	"strconv"
	"sync"
	"time"
)

func main() {
	count, _ := strconv.Atoi(os.Args[1])
	payload := bytes.Repeat([]byte("x"), 64)
	begin := make(chan time.Time, count)
	var ready sync.WaitGroup
	ready.Add(count)
	done := make(chan int, count)
	for i := 0; i < count; i++ {
		go func() {
			c, err := net.DialTimeout("tcp4", "127.0.0.1:"+os.Args[2], time.Second)
			if err != nil {
				panic(err)
			}
			defer c.Close()
			buf := make([]byte, 64)
			ready.Done()
			start := <-begin
			end := start.Add(3 * time.Second)
			c.SetDeadline(end.Add(2 * time.Second))
			n := 0
			for {
				if size, e := c.Write(payload); e != nil || size != 64 {
					panic("write")
				}
				if _, e := io.ReadFull(c, buf); e != nil || !bytes.Equal(buf, payload) {
					panic("read")
				}
				now := time.Now()
				if now.After(end) {
					break
				}
				if !now.Before(start) {
					n++
				}
			}
			done <- n
		}()
	}
	ready.Wait()
	start := time.Now().Add(time.Second)
	for i := 0; i < count; i++ {
		begin <- start
	}
	total := 0
	for i := 0; i < count; i++ {
		total += <-done
	}
	fmt.Println(total / 3)
}
