package api

import (
	"fmt"
	"math"
	"regexp"
	"sort"
	"strings"
)

// Device settings the fleet may push. Mirrors valid_config() in firmware
// app_cfg_json.c: the device rejects a whole push that contains an unknown
// key or out-of-range value, so the server refuses it up front instead.
type settingRule struct {
	maxLen  int      // strings: longest accepted value
	schemes []string // strings: required URL schemes (empty value allowed)
	min     int      // integers
	max     int
	integer bool
	boolean bool
}

var deviceSettings = map[string]settingRule{
	"wifi_ssid":            {maxLen: 32},
	"wifi_pass":            {maxLen: 64},
	"device_name":          {maxLen: 48},
	"mqtt_uri":             {maxLen: 128, schemes: []string{"mqtt://", "mqtts://", "ws://", "wss://"}},
	"mqtt_user":            {maxLen: 48},
	"mqtt_pass":            {maxLen: 64},
	"ha_prefix":            {maxLen: 32},
	"server_url":           {maxLen: 128, schemes: []string{"http://", "https://"}},
	"ui_pass":              {maxLen: 48},
	"nut_user":             {maxLen: 32},
	"nut_pass":             {maxLen: 64},
	"mqtt_min_interval_ms": {integer: true, min: 0, max: 60000},
	"batch_interval_s":     {integer: true, min: 5, max: 600},
	"hid_poll_ms":          {integer: true, min: 100, max: 10000},
	"upload_mode":          {integer: true, min: 0, max: 2},
	"wifi_tx_dbm":          {integer: true, min: 0, max: 20},
	"nut_enabled":          {boolean: true},
	"spill_to_flash":       {boolean: true},
}

// Identity and credentials belong to pairing, not configuration: a pushed
// hostname changes the device ID its credential is bound to, and a pushed
// server token replaces that credential — both lock the device out.
var identitySettings = map[string]string{
	"hostname":     "the hostname is the device identity; change it on the device itself",
	"server_token": "device credentials are issued by enrollment, not configuration",
}

var urlHostRe = regexp.MustCompile(`^[^\s/:][^\s]*$`)

func validateDeviceConfig(cfg map[string]any) error {
	keys := make([]string, 0, len(cfg))
	for k := range cfg {
		keys = append(keys, k)
	}
	sort.Strings(keys) // deterministic first error
	for _, k := range keys {
		if why, ok := identitySettings[k]; ok {
			return fmt.Errorf("%s: %s", k, why)
		}
		rule, ok := deviceSettings[k]
		if !ok {
			return fmt.Errorf("%s: unknown device setting", k)
		}
		v := cfg[k]
		switch {
		case rule.boolean:
			if _, ok := v.(bool); !ok {
				return fmt.Errorf("%s: must be true or false", k)
			}
		case rule.integer:
			n, ok := v.(float64)
			if !ok || n != math.Trunc(n) || n < float64(rule.min) || n > float64(rule.max) {
				return fmt.Errorf("%s: must be a whole number from %d to %d", k, rule.min, rule.max)
			}
			if k == "wifi_tx_dbm" && n > 0 && n < 8 {
				return fmt.Errorf("%s: use 0 (auto) or 8–20 dBm", k)
			}
		default:
			str, ok := v.(string)
			if !ok || len(str) > rule.maxLen {
				return fmt.Errorf("%s: must be text of at most %d bytes", k, rule.maxLen)
			}
			if len(rule.schemes) > 0 && str != "" && !validURL(str, rule.schemes) {
				return fmt.Errorf("%s: expected a URL like %shost:port", k, rule.schemes[0])
			}
		}
	}
	return nil
}

func validURL(v string, schemes []string) bool {
	for _, scheme := range schemes {
		if rest, ok := strings.CutPrefix(v, scheme); ok {
			return urlHostRe.MatchString(rest)
		}
	}
	return false
}
