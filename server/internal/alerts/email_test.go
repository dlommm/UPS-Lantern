package alerts

import (
	"bufio"
	"net"
	"strconv"
	"strings"
	"testing"
)

// fakeSMTP accepts one message and returns the DATA section on the channel.
func fakeSMTP(t *testing.T) (port int, got chan string) {
	t.Helper()
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { ln.Close() })
	got = make(chan string, 1)
	go func() {
		c, err := ln.Accept()
		if err != nil {
			return
		}
		defer c.Close()
		r := bufio.NewReader(c)
		say := func(s string) { c.Write([]byte(s + "\r\n")) }
		say("220 fake ESMTP")
		var data strings.Builder
		inData := false
		for {
			line, err := r.ReadString('\n')
			if err != nil {
				return
			}
			if inData {
				if line == ".\r\n" {
					inData = false
					got <- data.String()
					say("250 queued")
					continue
				}
				data.WriteString(line)
				continue
			}
			switch cmd := strings.ToUpper(strings.Fields(line)[0]); cmd {
			case "EHLO":
				say("250-fake")
				say("250 AUTH PLAIN")
			case "AUTH", "MAIL", "RCPT":
				if cmd == "AUTH" {
					say("235 ok")
				} else {
					say("250 ok")
				}
			case "DATA":
				inData = true
				say("354 go ahead")
			case "QUIT":
				say("221 bye")
				return
			default:
				say("250 ok")
			}
		}
	}()
	return ln.Addr().(*net.TCPAddr).Port, got
}

func TestSendEmailDeliversMessage(t *testing.T) {
	port, got := fakeSMTP(t)
	cfg := Config{SMTPHost: "127.0.0.1", SMTPPort: port, SMTPUser: "u", SMTPPass: "p",
		SMTPFrom: "ups@example.com", SMTPTo: "ops@example.com, oncall@example.com"}
	if err := sendEmail(cfg, "UPS rack: power lost", "UPS rack: power lost — running on battery"); err != nil {
		t.Fatalf("send via port %s: %v", strconv.Itoa(port), err)
	}
	msg := <-got
	for _, want := range []string{"Subject: UPS rack: power lost", "To: ops@example.com, oncall@example.com", "running on battery"} {
		if !strings.Contains(msg, want) {
			t.Fatalf("message missing %q:\n%s", want, msg)
		}
	}
}
