// Package vm is a thin VictoriaMetrics client: JSON-line import for writes,
// query_range pass-through for the dashboard.
package vm

import (
	"bytes"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"time"

	"upsmond/internal/ingest"
)

type Client struct {
	base string
	http *http.Client
}

func New(base string) *Client {
	return &Client{
		base: base,
		http: &http.Client{Timeout: 15 * time.Second},
	}
}

// Write imports records for one device. Groups by metric name into
// VictoriaMetrics' JSON-line import format with millisecond timestamps.
func (c *Client) Write(device string, recs []ingest.Record) error {
	if len(recs) == 0 {
		return nil
	}
	type series struct {
		vals []float64
		tss  []int64
	}
	byMetric := map[string]*series{}
	for _, r := range recs {
		s := byMetric[r.Field]
		if s == nil {
			s = &series{}
			byMetric[r.Field] = s
		}
		s.vals = append(s.vals, r.Value)
		s.tss = append(s.tss, r.TS.UnixMilli())
	}

	var buf bytes.Buffer
	for metric, s := range byMetric {
		line := map[string]any{
			"metric": map[string]string{
				"__name__": "ups_" + metric,
				"device":   device,
			},
			"values":     s.vals,
			"timestamps": s.tss,
		}
		if err := json.NewEncoder(&buf).Encode(line); err != nil {
			return err
		}
	}

	resp, err := c.http.Post(c.base+"/api/v1/import", "application/x-jsonlines", &buf)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	io.Copy(io.Discard, resp.Body)
	if resp.StatusCode/100 != 2 {
		return fmt.Errorf("vm import: HTTP %d", resp.StatusCode)
	}
	return nil
}

// Healthy reports whether VictoriaMetrics answers its /health endpoint.
func (c *Client) Healthy() bool {
	resp, err := c.http.Get(c.base + "/health")
	if err != nil {
		return false
	}
	defer resp.Body.Close()
	io.Copy(io.Discard, resp.Body)
	return resp.StatusCode/100 == 2
}

// QueryRange proxies a PromQL range query and returns the raw JSON response.
func (c *Client) QueryRange(query string, start, end time.Time, stepSeconds float64) ([]byte, error) {
	v := url.Values{}
	v.Set("query", query)
	v.Set("start", fmt.Sprintf("%d", start.Unix()))
	v.Set("end", fmt.Sprintf("%d", end.Unix()))
	v.Set("step", fmt.Sprintf("%g", stepSeconds))

	resp, err := c.http.Get(c.base + "/api/v1/query_range?" + v.Encode())
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	b, err := io.ReadAll(resp.Body)
	if err != nil {
		return nil, err
	}
	if resp.StatusCode/100 != 2 {
		return nil, fmt.Errorf("vm query: HTTP %d: %s", resp.StatusCode, b)
	}
	return b, nil
}

// Export returns raw high-resolution samples (no step decimation) for a
// metric+device in a time window — this is where sub-second detail lives.
func (c *Client) Export(metric, device string, start, end time.Time) ([]byte, error) {
	v := url.Values{}
	v.Set("match[]", fmt.Sprintf(`%s{device=%q}`, metric, device))
	v.Set("start", fmt.Sprintf("%d", start.Unix()))
	v.Set("end", fmt.Sprintf("%d", end.Unix()))

	resp, err := c.http.Get(c.base + "/api/v1/export?" + v.Encode())
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	b, err := io.ReadAll(resp.Body)
	if err != nil {
		return nil, err
	}
	if resp.StatusCode/100 != 2 {
		return nil, fmt.Errorf("vm export: HTTP %d", resp.StatusCode)
	}
	return b, nil
}
