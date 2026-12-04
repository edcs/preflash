package main

import (
	"bytes"
	"errors"
	"testing"

	"github.com/edcs/preflash/internal/client"
	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

func TestWebPortLinesNameTheComputersPort(t *testing.T) {
	assert.Equal(t, []string{"localhost:8080 (firmware port 80)", "localhost:81"},
		webPortLines([]client.WebPort{{Firmware: 80, Host: 8080}, {Firmware: 81, Host: 81}}))
	assert.Empty(t, webPortLines(nil))
}

func TestAllowLowPortsOnLinuxAsksSudo(t *testing.T) {
	var out bytes.Buffer
	var ran []string
	err := allowLowPortsOn(&out, "linux", func(name string, args ...string) error {
		ran = append([]string{name}, args...)
		return nil
	})
	require.NoError(t, err)
	assert.Equal(t, []string{"sudo", "sysctl", "net.ipv4.ip_unprivileged_port_start=0"}, ran)
	assert.Contains(t, out.String(), "This runs: sudo sysctl net.ipv4.ip_unprivileged_port_start=0")
	assert.Contains(t, out.String(), "until the computer restarts")
}

func TestAllowLowPortsPassesOnSudosFailure(t *testing.T) {
	err := allowLowPortsOn(&bytes.Buffer{}, "linux", func(string, ...string) error { return errors.New("refused") })
	assert.ErrorContains(t, err, "refused")
}

func TestAllowLowPortsOnMacOSChangesNothing(t *testing.T) {
	var out bytes.Buffer
	err := allowLowPortsOn(&out, "darwin", func(string, ...string) error {
		t.Fatal("ran a command")
		return nil
	})
	require.NoError(t, err)
	assert.Contains(t, out.String(), "nothing to change")
}
