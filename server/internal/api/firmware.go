package api

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"strconv"
	"strings"
)

// ESP-IDF image layout: a 24-byte image header, an 8-byte segment header,
// then esp_app_desc_t (magic, secure_version, reserved[2], version[32], ...).
const (
	espImageMagic    = 0xE9
	appDescOffset    = 24 + 8
	appDescMagic     = 0xABCD5432
	appVersionOffset = appDescOffset + 16
	partTableMagic   = 0x50AA // 0xAA 0x50 little-endian
	mergedAppOffset  = 0x20000
)

// appImageVersion returns the firmware version embedded in an application
// image, or an error when the bytes are not an ESP-IDF app image.
func appImageVersion(img []byte) (string, error) {
	if len(img) < appVersionOffset+32 || img[0] != espImageMagic {
		return "", fmt.Errorf("not an ESP32 application image")
	}
	if binary.LittleEndian.Uint32(img[appDescOffset:]) != appDescMagic {
		return "", fmt.Errorf("application descriptor missing")
	}
	v := img[appVersionOffset : appVersionOffset+32]
	if i := bytes.IndexByte(v, 0); i >= 0 {
		v = v[:i]
	}
	return string(v), nil
}

// validateFirmwareFile rejects uploads that would brick the flasher or put
// devices into an update loop: wrong file type, or an app image whose
// embedded version differs from the version it is published under (devices
// would reinstall it on every check-in).
func validateFirmwareFile(name, version string, b []byte) error {
	checkApp := func(img []byte) error {
		got, err := appImageVersion(img)
		if err != nil {
			return err
		}
		if got != version {
			return fmt.Errorf("image reports version %q but is being published as %q", got, version)
		}
		return nil
	}
	switch name {
	case "ups_monitor.bin":
		return checkApp(b)
	case "merged.bin":
		if len(b) <= mergedAppOffset || b[0] != espImageMagic {
			return fmt.Errorf("not a merged ESP32 flash image")
		}
		return checkApp(b[mergedAppOffset:])
	case "bootloader.bin":
		if len(b) == 0 || b[0] != espImageMagic {
			return fmt.Errorf("not an ESP32 bootloader image")
		}
	case "partition-table.bin":
		if len(b) < 2 || binary.LittleEndian.Uint16(b) != partTableMagic {
			return fmt.Errorf("not an ESP32 partition table")
		}
	}
	return nil
}

// compareVersions orders dotted versions numerically ("0.10.0" > "0.9.1");
// non-numeric parts compare as text, and a pre-release suffix ("-rc1") sorts
// before the release.
func compareVersions(a, b string) int {
	ac, apre, _ := strings.Cut(a, "-")
	bc, bpre, _ := strings.Cut(b, "-")
	ap, bp := strings.Split(ac, "."), strings.Split(bc, ".")
	for i := 0; i < len(ap) || i < len(bp); i++ {
		var x, y string
		if i < len(ap) {
			x = ap[i]
		}
		if i < len(bp) {
			y = bp[i]
		}
		xn, xerr := strconv.Atoi(x)
		yn, yerr := strconv.Atoi(y)
		switch {
		case xerr == nil && yerr == nil:
			if xn != yn {
				if xn < yn {
					return -1
				}
				return 1
			}
		case x != y:
			return strings.Compare(x, y)
		}
	}
	switch {
	case apre == bpre:
		return 0
	case apre == "":
		return 1
	case bpre == "":
		return -1
	}
	return strings.Compare(apre, bpre)
}
