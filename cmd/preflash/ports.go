package main

import (
	"flag"
	"fmt"
	"io"
	"os"
	"os/exec"
	"runtime"
	"strconv"

	"github.com/edcs/preflash/internal/client"
)

// webPortLines says where each of the firmware's web servers answers on this computer.
func webPortLines(ports []client.WebPort) []string {
	var lines []string
	for _, p := range ports {
		address := "localhost:" + strconv.Itoa(p.Host)
		if p.Host != p.Firmware {
			address += fmt.Sprintf(" (firmware port %d)", p.Firmware)
		}
		lines = append(lines, address)
	}
	return lines
}

// allowLowPorts lets programs listen on ports below 1024, so firmware's port 80 is port 80
// here too. Firmware binds mid-run, when no terminal is free for sudo's password, so this is
// a command of its own.
func allowLowPorts(args []string) error {
	flags := flag.NewFlagSet("allow-low-ports", flag.ContinueOnError)
	flags.SetOutput(io.Discard)
	if err := noArguments(flags, args); err != nil {
		return err
	}
	return allowLowPortsOn(os.Stdout, runtime.GOOS, func(name string, args ...string) error {
		cmd := exec.Command(name, args...)
		cmd.Stdin, cmd.Stdout, cmd.Stderr = os.Stdin, os.Stdout, os.Stderr
		return cmd.Run()
	})
}

func allowLowPortsOn(out io.Writer, system string, run func(name string, args ...string) error) error {
	if system != "linux" {
		fmt.Fprintln(out, "macOS lets any user listen on low ports, so there's nothing to change.")
		return nil
	}
	fmt.Fprintln(out, "This runs: sudo sysctl net.ipv4.ip_unprivileged_port_start=0")
	fmt.Fprintln(out, "It lets programs listen on ports below 1024 until the computer restarts.")
	return run("sudo", "sysctl", "net.ipv4.ip_unprivileged_port_start=0")
}
