// Package logbuf keeps the server's recent log output in memory so it can be
// read from the admin API without shell access to the Docker host.
package logbuf

import (
	"sync"
)

type Buffer struct {
	mu    sync.Mutex
	buf   []byte
	head  int
	total int64
}

func New(capacity int) *Buffer {
	return &Buffer{buf: make([]byte, capacity)}
}

// Write implements io.Writer (fed via io.MultiWriter alongside stderr).
func (b *Buffer) Write(p []byte) (int, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	for _, c := range p {
		b.buf[b.head] = c
		b.head = (b.head + 1) % len(b.buf)
	}
	b.total += int64(len(p))
	return len(p), nil
}

// Dump returns the most recent log text.
func (b *Buffer) Dump() []byte {
	b.mu.Lock()
	defer b.mu.Unlock()
	n := int64(len(b.buf))
	if b.total < n {
		n = b.total
	}
	out := make([]byte, n)
	start := (b.head - int(n) + len(b.buf)*2) % len(b.buf)
	for i := int64(0); i < n; i++ {
		out[i] = b.buf[(start+int(i))%len(b.buf)]
	}
	return out
}
