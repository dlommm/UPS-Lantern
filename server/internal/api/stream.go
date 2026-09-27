// Live change stream: server-sent events carrying every ingested metric
// record plus timeline events, consumed by the fleet UI's Live page.
package api

import (
	"encoding/json"
	"fmt"
	"net/http"
	"sync"
	"time"
)

// Broker fans messages out to any number of SSE subscribers. Slow consumers
// drop messages rather than block ingest.
type Broker struct {
	mu        sync.Mutex
	subs      map[chan []byte]struct{}
	done      chan struct{}
	closeOnce sync.Once
}

func NewBroker() *Broker {
	return &Broker{subs: map[chan []byte]struct{}{}, done: make(chan struct{})}
}

// Close ends every open stream (server shutdown); browsers reconnect.
func (b *Broker) Close() { b.closeOnce.Do(func() { close(b.done) }) }

func (b *Broker) subscribe() chan []byte {
	ch := make(chan []byte, 256)
	b.mu.Lock()
	b.subs[ch] = struct{}{}
	b.mu.Unlock()
	return ch
}

func (b *Broker) unsubscribe(ch chan []byte) {
	b.mu.Lock()
	delete(b.subs, ch)
	b.mu.Unlock()
}

// Publish sends v (JSON-marshalled) to all subscribers, dropping on backpressure.
func (b *Broker) Publish(v any) {
	msg, err := json.Marshal(v)
	if err != nil {
		return
	}
	b.mu.Lock()
	for ch := range b.subs {
		select {
		case ch <- msg:
		default: // subscriber lagging: drop
		}
	}
	b.mu.Unlock()
}

func (s *Server) handleStream(w http.ResponseWriter, r *http.Request) {
	fl, ok := w.(http.Flusher)
	if !ok || s.Stream == nil {
		http.Error(w, "streaming unsupported", http.StatusInternalServerError)
		return
	}
	w.Header().Set("Content-Type", "text/event-stream")
	w.Header().Set("Cache-Control", "no-cache")
	w.Header().Set("X-Accel-Buffering", "no")

	ch := s.Stream.subscribe()
	defer s.Stream.unsubscribe(ch)

	keepalive := time.NewTicker(20 * time.Second)
	defer keepalive.Stop()

	for {
		select {
		case <-r.Context().Done():
			return
		case <-s.Stream.done:
			return
		case <-keepalive.C:
			fmt.Fprint(w, ": keepalive\n\n")
			fl.Flush()
		case msg := <-ch:
			fmt.Fprintf(w, "data: %s\n\n", msg)
			fl.Flush()
		}
	}
}
