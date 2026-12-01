package board

import (
	"encoding/json"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

const stock = "../../boards/esp32-s3-touch-lcd-4b.yaml"

func TestExtendsAppliesChanges(t *testing.T) {
	b, err := Load("testdata/snoozel-like.yaml")
	require.NoError(t, err)
	assert.Equal(t, 480, b.Display.Width)
	require.NotNil(t, b.Backlight.Enable)
	assert.Equal(t, 43, *b.Backlight.Enable)
	assert.Equal(t, 4, b.Backlight.Pin) // the parent's value survives
	assert.Equal(t, "Modded 4B", b.Name)
}

func TestStockBoard(t *testing.T) {
	b, err := Load(stock)
	require.NoError(t, err)
	assert.Equal(t, "ESP32-S3-Touch-LCD-4B", b.Name)
	assert.True(t, b.Backlight.ActiveLow)
	assert.Nil(t, b.Backlight.Enable)
	assert.Equal(t, "es8311", b.AudioCodec)
	assert.Contains(t, b.I2C, Chip{Chip: "pcf85063", Address: 0x51})
	assert.Contains(t, b.I2C, Chip{Chip: "qmi8658", Address: 0x6b})
	assert.Contains(t, b.I2C, Chip{Chip: "axp2101", Address: 0x34})
}

func TestResolveShape(t *testing.T) {
	b, err := Load("testdata/snoozel-like.yaml")
	require.NoError(t, err)
	out, err := Resolve(b)
	require.NoError(t, err)
	var m map[string]any
	require.NoError(t, json.Unmarshal(out, &m))
	assert.Equal(t, float64(480), m["display"].(map[string]any)["width"])
	assert.Equal(t, float64(43), m["backlight"].(map[string]any)["enable_pin"])
	assert.Equal(t, "es8311", m["audio_codec"])
}

func TestStockBoardsAreListedAndLoadByName(t *testing.T) {
	assert.Contains(t, Stock(), "ESP32-S3-Touch-LCD-4B")
	b, err := LoadStock("ESP32-S3-Touch-LCD-4B")
	require.NoError(t, err)
	assert.Equal(t, 480, b.Display.Width)
}

func TestLoadStockSaysWhenThereIsNone(t *testing.T) {
	_, err := LoadStock("no-such-board")
	assert.ErrorIs(t, err, fs.ErrNotExist)
}

func TestUnknownKeyNamesIt(t *testing.T) {
	_, err := Load("testdata/typo.yaml")
	require.Error(t, err)
	assert.Contains(t, err.Error(), "backlite")
}

func TestMissingParentNamesIt(t *testing.T) {
	_, err := Load("testdata/missing-parent.yaml")
	require.Error(t, err)
	assert.Contains(t, err.Error(), "no-such-board")
}

func TestExtendsLoopIsAnError(t *testing.T) {
	_, err := Load("testdata/loop-a.yaml")
	require.Error(t, err)
	assert.Contains(t, err.Error(), "loop")
}

func TestHugePinIsRejected(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "huge.yaml")
	require.NoError(t, os.WriteFile(path, []byte("name: Huge\nextends: ESP32-S3-Touch-LCD-4B\nchanges:\n  backlight:\n    enable: gpio99999999999999999999\n"), 0o644))
	_, err := Load(path)
	require.Error(t, err)
	assert.Contains(t, err.Error(), "out of range")
}

func TestMissingBacklightKeyNamesIt(t *testing.T) {
	for _, key := range []string{"pin", "active_low"} {
		t.Run(key, func(t *testing.T) {
			path := filepath.Join(t.TempDir(), "board.yaml")
			other := map[string]string{"pin": "active_low: true", "active_low": "pin: gpio4"}[key]
			src := "name: X\ndisplay:\n  width: 480\n  height: 320\ni2c: []\nbacklight:\n  " + other + "\naudio_codec: es8311\n"
			require.NoError(t, os.WriteFile(path, []byte(src), 0o644))
			_, err := Load(path)
			require.Error(t, err)
			assert.Contains(t, err.Error(), "backlight."+key)
		})
	}
}

func TestErrorsNameTheAbsolutePath(t *testing.T) {
	dir := t.TempDir()
	t.Chdir(dir)
	require.NoError(t, os.WriteFile("typo.yaml", []byte("name: Typo\nextends: ESP32-S3-Touch-LCD-4B\nchanges:\n  backlight:\n    pin: nope\n"), 0o644))
	require.NoError(t, os.WriteFile("size.yaml", []byte("name: Size\nextends: ESP32-S3-Touch-LCD-4B\nchanges:\n  display:\n    width: 0\n"), 0o644))

	for _, name := range []string{"typo.yaml", "size.yaml"} {
		_, err := Load(name)
		require.Error(t, err)
		resolved, evalErr := filepath.EvalSymlinks(dir)
		require.NoError(t, evalErr)
		abs := filepath.Join(dir, name)
		assert.True(t, strings.Contains(err.Error(), abs) || strings.Contains(err.Error(), filepath.Join(resolved, name)), err.Error())
	}
}

func TestABoardKnowsWhatItWasBasedOn(t *testing.T) {
	b, err := Load("../../tests/fixtures/snoozel-4b.yaml")
	require.NoError(t, err)
	assert.Equal(t, "ESP32-S3-Touch-LCD-4B", b.Base)
	assert.Equal(t, []Change{{Path: "backlight.enable", Value: "gpio43"}}, b.Changes)
}

func TestAChainKeepsItsRootAndEveryChange(t *testing.T) {
	dir := t.TempDir()
	require.NoError(t, os.WriteFile(filepath.Join(dir, "one.yaml"), []byte(
		"extends: ESP32-S3-Touch-LCD-4B\nname: one\nchanges:\n  backlight: {enable: gpio1}\n"), 0o644))
	require.NoError(t, os.WriteFile(filepath.Join(dir, "two.yaml"), []byte(
		"extends: one.yaml\nname: two\nchanges:\n  audio_codec: es7210\n  backlight: {enable: gpio2}\n"), 0o644))

	b, err := Load(filepath.Join(dir, "two.yaml"))

	require.NoError(t, err)
	assert.Equal(t, "ESP32-S3-Touch-LCD-4B", b.Base)
	assert.Equal(t, []Change{{Path: "audio_codec", Value: "es7210"}, {Path: "backlight.enable", Value: "gpio2"}}, b.Changes)
}

func TestAStockBoardHasNoBase(t *testing.T) {
	b, err := LoadStock("ESP32-S3-Touch-LCD-4B")
	require.NoError(t, err)
	assert.Empty(t, b.Base)
	assert.Empty(t, b.Changes)
}

func TestTheRuntimeDoesNotSeeTheLineage(t *testing.T) {
	b, err := Load("../../tests/fixtures/snoozel-4b.yaml")
	require.NoError(t, err)
	out, err := Resolve(b)
	require.NoError(t, err)
	assert.NotContains(t, string(out), "gpio43")
	assert.NotContains(t, string(out), "Base")
}

func TestAChangedListReadsAsReplaced(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "b.yaml")
	require.NoError(t, os.WriteFile(path, []byte(
		"extends: ESP32-S3-Touch-LCD-4B\nchanges:\n  i2c:\n    - {chip: gt911, address: 0x5d}\n    - {chip: axp2101, address: 0x34}\n"), 0o644))

	b, err := Load(path)

	require.NoError(t, err)
	assert.Equal(t, []Change{{Path: "i2c", Value: "replaced"}}, b.Changes)
}

func TestReloadReadsTheFileAgain(t *testing.T) {
	path := filepath.Join(t.TempDir(), "b.yaml")
	require.NoError(t, os.WriteFile(path, []byte("extends: ESP32-S3-Touch-LCD-4B\nname: first\n"), 0o644))
	b, err := Load(path)
	require.NoError(t, err)

	require.NoError(t, os.WriteFile(path, []byte("extends: ESP32-S3-Touch-LCD-4B\nname: second\n"), 0o644))
	b, err = Reload(b)

	require.NoError(t, err)
	assert.Equal(t, "second", b.Name)
}

func TestReloadLeavesAStockBoardAlone(t *testing.T) {
	b, err := LoadStock("ESP32-S3-Touch-LCD-4B")
	require.NoError(t, err)
	again, err := Reload(b)
	require.NoError(t, err)
	assert.Equal(t, b, again)
}

func writeBoard(t *testing.T, src string) string {
	t.Helper()
	path := filepath.Join(t.TempDir(), "board.yaml")
	require.NoError(t, os.WriteFile(path, []byte(src), 0o644))
	return path
}

func TestThe349BoardFollowsItsV2Wiring(t *testing.T) {
	b, err := LoadStock("ESP32-S3-Touch-LCD-3.49-V2")
	require.NoError(t, err)
	assert.Equal(t, "axs15231b", b.Display.Controller)
	assert.Equal(t, 172, b.Display.Width)
	assert.Equal(t, 640, b.Display.Height)
	assert.Equal(t, "be", b.Display.ByteOrder)
	assert.ElementsMatch(t, []Chip{
		{Chip: "tca9554", Address: 0x20},
		{Chip: "qmi8658", Address: 0x6b},
		{Chip: "pcf85063", Address: 0x51},
		{Chip: "axs15231b", Address: 0x3b, Bus: 1},
	}, b.I2C)
	assert.Equal(t, 42, b.Backlight.Pin)
	assert.True(t, b.Backlight.ActiveLow)
	assert.Nil(t, b.Backlight.Enable)
	require.NotNil(t, b.Backlight.EnableExpander)
	assert.Equal(t, 1, *b.Backlight.EnableExpander)
	assert.Nil(t, b.PowerAmp)
}

func TestByteOrderDefaultsToLittleEndian(t *testing.T) {
	b, err := Load(stock)
	require.NoError(t, err)
	assert.Equal(t, "le", b.Display.ByteOrder)
}

func TestABadByteOrderNamesIt(t *testing.T) {
	path := writeBoard(t, "name: X\nextends: ESP32-S3-Touch-LCD-4B\nchanges:\n  display:\n    byte_order: middle\n")
	_, err := Load(path)
	require.Error(t, err)
	assert.Contains(t, err.Error(), "display.byte_order")
}

func TestTheBusMustBeOneTheChipHas(t *testing.T) {
	path := writeBoard(t, "name: X\ndisplay:\n  width: 480\n  height: 320\ni2c:\n  - {chip: gt911, address: 0x5d, bus: 2}\nbacklight:\n  pin: gpio4\n  active_low: true\naudio_codec: none\n")
	_, err := Load(path)
	require.Error(t, err)
	assert.Contains(t, err.Error(), "i2c[0].bus")
}

func TestTheAmpSwitchComesFromTheBoard(t *testing.T) {
	b, err := Load(stock)
	require.NoError(t, err)
	require.NotNil(t, b.PowerAmp)
	assert.Equal(t, 3, *b.PowerAmp)
}

func TestExpanderBitsReachTheRuntime(t *testing.T) {
	b, err := LoadStock("ESP32-S3-Touch-LCD-3.49-V2")
	require.NoError(t, err)
	out, err := Resolve(b)
	require.NoError(t, err)
	var m map[string]any
	require.NoError(t, json.Unmarshal(out, &m))
	assert.Equal(t, float64(1), m["backlight"].(map[string]any)["enable_expander_bit"])
	assert.Equal(t, "be", m["display"].(map[string]any)["byte_order"])
	assert.NotContains(t, m, "power_amp_bit")

	chips := m["i2c"].([]any)
	buses := map[float64]float64{}
	for _, c := range chips {
		chip := c.(map[string]any)
		buses[chip["address"].(float64)] = chip["bus"].(float64)
	}
	assert.Equal(t, float64(1), buses[0x3b])
	assert.Equal(t, float64(0), buses[0x20])

	b, err = Load(stock)
	require.NoError(t, err)
	out, err = Resolve(b)
	require.NoError(t, err)
	require.NoError(t, json.Unmarshal(out, &m))
	assert.Equal(t, float64(3), m["power_amp_bit"])
}

func TestAPinCanReplaceAnExpanderEnable(t *testing.T) {
	path := writeBoard(t, "name: X\nextends: ESP32-S3-Touch-LCD-3.49-V2\nchanges:\n  backlight:\n    enable: gpio43\n")
	b, err := Load(path)
	require.NoError(t, err)
	require.NotNil(t, b.Backlight.Enable)
	assert.Equal(t, 43, *b.Backlight.Enable)
	assert.Nil(t, b.Backlight.EnableExpander)
}

func TestAnExpanderEnableNeedsAnExpander(t *testing.T) {
	path := writeBoard(t, "name: X\ndisplay:\n  width: 480\n  height: 320\ni2c: []\nbacklight:\n  pin: gpio4\n  active_low: true\n  enable: exio1\naudio_codec: none\n")
	_, err := Load(path)
	require.Error(t, err)
	assert.Contains(t, err.Error(), "tca9554")
}

func TestExpanderBitsAreChecked(t *testing.T) {
	for _, src := range []string{
		"name: X\nextends: ESP32-S3-Touch-LCD-4B\nchanges:\n  backlight:\n    enable: exio8\n",
		"name: X\nextends: ESP32-S3-Touch-LCD-4B\nchanges:\n  power_amp: gpio3\n",
		"name: X\nextends: ESP32-S3-Touch-LCD-4B\nchanges:\n  backlight:\n    enable_expander: 1\n",
	} {
		_, err := Load(writeBoard(t, src))
		assert.Error(t, err, src)
	}
}

const buttonBoardHead = "name: X\ndisplay:\n  width: 480\n  height: 320\ni2c:\n  - {chip: tca9554, address: 0x20}\n  - {chip: axp2101, address: 0x34}\nbacklight:\n  pin: gpio4\n  active_low: true\naudio_codec: none\n"

func TestButtonsParse(t *testing.T) {
	b, err := Load(writeBoard(t, buttonBoardHead+`buttons:
  - {name: BOOT, gpio: gpio0, active_low: true}
  - {name: X, expander: tca9554.3, active_low: true}
  - {name: PWR, axp2101: pwrkey}
  - {name: RST, reset: en}
  - {name: P2, power: {key: gpio16, active_low: true, hold: tca9554.6}}
  - {name: P3, power: {key: gpio17, active_low: false, hold: gpio18}}
`))
	require.NoError(t, err)
	require.Len(t, b.Buttons, 6)
	boot := b.Buttons[0]
	assert.Equal(t, "BOOT", boot.Name)
	require.NotNil(t, boot.GPIO)
	assert.Equal(t, 0, *boot.GPIO)
	assert.True(t, boot.ActiveLow)
	require.NotNil(t, b.Buttons[1].Expander)
	assert.Equal(t, 3, *b.Buttons[1].Expander)
	assert.Equal(t, "pwrkey", b.Buttons[2].AXP2101)
	assert.Equal(t, "en", b.Buttons[3].Reset)
	p := b.Buttons[4].Power
	require.NotNil(t, p)
	assert.Equal(t, 16, p.Key)
	assert.True(t, p.ActiveLow)
	assert.Nil(t, p.HoldGPIO)
	require.NotNil(t, p.HoldExpander)
	assert.Equal(t, 6, *p.HoldExpander)
	p = b.Buttons[5].Power
	require.NotNil(t, p)
	assert.False(t, p.ActiveLow)
	require.NotNil(t, p.HoldGPIO)
	assert.Equal(t, 18, *p.HoldGPIO)

	out, err := Resolve(b)
	require.NoError(t, err)
	var m struct {
		Buttons []map[string]any `json:"buttons"`
	}
	require.NoError(t, json.Unmarshal(out, &m))
	require.Len(t, m.Buttons, 6)
	assert.Equal(t, map[string]any{"name": "BOOT", "kind": "gpio", "pin": float64(0), "active_low": true}, m.Buttons[0])
	assert.Equal(t, map[string]any{"name": "X", "kind": "expander", "pin": float64(3), "active_low": true}, m.Buttons[1])
	assert.Equal(t, "axp2101", m.Buttons[2]["kind"])
	assert.Equal(t, "reset", m.Buttons[3]["kind"])
	assert.Equal(t, map[string]any{"name": "P2", "kind": "power", "pin": float64(16), "active_low": true, "hold_expander_bit": float64(6)}, m.Buttons[4])
	assert.Equal(t, float64(18), m.Buttons[5]["hold_pin"])
}

func TestAButtonNeedsExactlyOneKind(t *testing.T) {
	for _, line := range []string{
		"{name: A, gpio: gpio0, reset: en}",
		"{name: A}",
	} {
		_, err := Load(writeBoard(t, buttonBoardHead+"buttons:\n  - "+line+"\n"))
		require.Error(t, err, line)
		assert.Contains(t, err.Error(), "buttons: A needs exactly one of gpio, expander, axp2101, reset or power")
	}
}

func TestButtonNamesAreShortAndPlain(t *testing.T) {
	for _, name := range []string{"A,B", "A@1", "SIXSIX", "A B", "Ü"} {
		_, err := Load(writeBoard(t, buttonBoardHead+"buttons:\n  - {name: \""+name+"\", reset: en}\n"))
		require.Error(t, err, name)
		assert.Contains(t, err.Error(), fmt.Sprintf("buttons: %q must be 1-5 letters, digits, - or _", name))
	}
	for _, name := range []string{"BOOT", "KEY_1", "up-2", "PWR"} {
		_, err := Load(writeBoard(t, buttonBoardHead+"buttons:\n  - {name: \""+name+"\", reset: en}\n"))
		assert.NoError(t, err, name)
	}
}

func TestAPowerHoldPinMustExist(t *testing.T) {
	_, err := Load(writeBoard(t, buttonBoardHead+"buttons:\n  - {name: P, power: {key: gpio16, active_low: true, hold: gpio99}}\n"))
	require.Error(t, err)
	assert.Contains(t, err.Error(), `buttons: P: power.hold "gpio99" is out of range`)
}

func TestButtonNamesAreUnique(t *testing.T) {
	_, err := Load(writeBoard(t, buttonBoardHead+"buttons:\n  - {name: A, reset: en}\n  - {name: A, gpio: gpio0, active_low: true}\n"))
	require.Error(t, err)
	assert.Contains(t, err.Error(), "buttons: two named A")
}

func TestAxp2101ButtonNeedsTheChip(t *testing.T) {
	src := "name: X\ndisplay:\n  width: 480\n  height: 320\ni2c: []\nbacklight:\n  pin: gpio4\n  active_low: true\naudio_codec: none\nbuttons:\n  - {name: PWR, axp2101: pwrkey}\n"
	_, err := Load(writeBoard(t, src))
	require.Error(t, err)
	assert.Contains(t, err.Error(), "buttons: PWR uses axp2101 but the board has no axp2101")
}

func TestStockBoardsListTheirButtons(t *testing.T) {
	names := func(b Board) []string {
		var out []string
		for _, btn := range b.Buttons {
			out = append(out, btn.Name)
		}
		return out
	}
	b, err := LoadStock("ESP32-S3-Touch-LCD-4B")
	require.NoError(t, err)
	assert.Equal(t, []string{"PWR", "BOOT", "RST"}, names(b))
	b, err = LoadStock("ESP32-S3-Touch-LCD-3.49-V2")
	require.NoError(t, err)
	assert.Equal(t, []string{"PWR", "BOOT", "RST"}, names(b))
	p := b.Buttons[0].Power
	require.NotNil(t, p)
	assert.Equal(t, 16, p.Key)
	assert.True(t, p.ActiveLow)
	require.NotNil(t, p.HoldExpander)
	assert.Equal(t, 6, *p.HoldExpander)
}

func TestPSRAMComesFromTheBoardFile(t *testing.T) {
	b, err := Load(stock)
	require.NoError(t, err)
	require.NotNil(t, b.PSRAMBytes)
	assert.Equal(t, int64(8388608), *b.PSRAMBytes)
	out, err := Resolve(b)
	require.NoError(t, err)
	assert.Contains(t, string(out), `"psram_bytes":8388608`)

	// A board that says nothing leaves the key out.
	none := writeBoard(t, "name: X\ndisplay:\n  width: 480\n  height: 320\ni2c: []\nbacklight:\n  pin: gpio4\n  active_low: true\naudio_codec: none\n")
	b, err = Load(none)
	require.NoError(t, err)
	assert.Nil(t, b.PSRAMBytes)
	out, err = Resolve(b)
	require.NoError(t, err)
	assert.NotContains(t, string(out), "psram_bytes")

	// An extending board inherits it and may change it.
	b, err = Load(writeBoard(t, "name: X\nextends: ESP32-S3-Touch-LCD-4B\n"))
	require.NoError(t, err)
	require.NotNil(t, b.PSRAMBytes)
	assert.Equal(t, int64(8388608), *b.PSRAMBytes)
	b, err = Load(writeBoard(t, "name: X\nextends: ESP32-S3-Touch-LCD-4B\nchanges:\n  psram_mb: 2\n"))
	require.NoError(t, err)
	require.NotNil(t, b.PSRAMBytes)
	assert.Equal(t, int64(2*1024*1024), *b.PSRAMBytes)
}

func TestABadPSRAMSizeNamesIt(t *testing.T) {
	for _, value := range []string{"0", "-1", `"lots"`, "8.5"} {
		_, err := Load(writeBoard(t, "name: X\nextends: ESP32-S3-Touch-LCD-4B\nchanges:\n  psram_mb: "+value+"\n"))
		require.Error(t, err, value)
		assert.Contains(t, err.Error(), "psram_mb", value)
	}
}
