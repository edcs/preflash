// Package client talks to a running app over its control socket.
package client

import (
	"bufio"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"net"
	"os"
	"syscall"
	"time"
)

// Protocol is the version of the socket's wire format this client speaks.
const Protocol = 1

// A stale socket and an app part way through a restart look the same from here, so
// a dial gives a refused socket this long to come back.
const refusedGrace = 500 * time.Millisecond

// A restart takes as long as the firmware's process does to start, with no build.
const restartGrace = 15 * time.Second

// A boot replaces a stale socket by removing it and binding anew, so the file can be
// missing for a moment on the way to coming back.
const replaceGrace = 100 * time.Millisecond

// Quit lets queued console lines finish, each with a second to show progress, so a long
// queue can take a while.
const quitGrace = 30 * time.Second

const helloGrace = 2 * time.Second

const dialPause = 20 * time.Millisecond

// How many times Quit asks again.
const quitTries = 2

var (
	// ErrNotRunning means no app answers on the socket.
	ErrNotRunning = errors.New("no app is running")
	// ErrStopped means the app went away while talking to it.
	ErrStopped = errors.New("the app stopped")
)

// Client is one connection to an app. It isn't safe for concurrent use.
type Client struct {
	conn    net.Conn
	path    string
	reader  *bufio.Reader
	lastID  int
	pending []Event
	Hello   Hello
}

// Hello is what an app says about itself when a client connects.
type Hello struct {
	Protocol int    `json:"protocol"`
	Project  string `json:"project"`
	Board    string `json:"board"`
	PID      int    `json:"pid"`
}

// Status is a running app's state.
// WebPort is a port the firmware listens on, and the computer's port that serves it. They
// differ when the computer refused the firmware's own.
type WebPort struct {
	Firmware int `json:"firmware"`
	Host     int `json:"host"`
}

type Status struct {
	Project   string `json:"project"`
	Board     string `json:"board"`
	Width     int    `json:"width"`
	Height    int    `json:"height"`
	PID       int    `json:"pid"`
	UptimeMs  int64  `json:"uptime_ms"`
	Backlight int    `json:"backlight"`
	Rotation  int    `json:"rotation"`
	// BoardRotation is the way the board is turned, clockwise, which the window turns by.
	// Rotation stays LVGL's.
	BoardRotation int    `json:"board_rotation"`
	Frames        uint64 `json:"frames"`
	FPS           int    `json:"fps"`
	WiFi          string `json:"wifi"`
	// SerialPort is the path a companion app opens, empty if the app has no port.
	SerialPort string `json:"serial_port"`
	// WebPorts are the TCP ports the firmware listens on, in the order it bound them.
	WebPorts []WebPort `json:"web_ports"`
	// Crashed says firmware has crashed and the app is held where it stopped.
	Crashed bool `json:"crashed"`
	// Buttons are the board's buttons in the board file's order, which is the window's strip.
	Buttons []ButtonState `json:"buttons"`
	// Power is "on", "off" or "download", or empty from an app that doesn't say.
	Power string `json:"power"`
}

// ButtonState is one of the board's buttons. Wiring says what it's wired to, as the window's
// tooltip does.
type ButtonState struct {
	Name   string `json:"name"`
	Wiring string `json:"wiring"`
	Down   bool   `json:"down"`
}

// Event is a message from the app that answers no request.
type Event struct {
	Kind   string      // "serial", "dropped", "restarting", "trace", "frame", "audio_format", "audio" or "audio_stop"
	Data   []byte      // what came out of the serial stream
	Bytes  int         // how much a serial dropped event lost
	Stream string      // which stream a dropped event lost frames from; empty means serial
	Frames int         // how many audio frames a dropped event lost
	Audio  AudioEvent  // an audio event's content
	Trace  TraceRecord // a trace event's record
	Frame  uint64      // the number of the frame a "frame" event says is ready
}

// AudioEvent is what an audio_format, audio or audio_stop event carries. Samples are signed
// 16-bit and interleaved, Channels to a frame.
type AudioEvent struct {
	Rate, Channels int
	Samples        []int16
	Stop           bool
}

// wire is every field a reply or an event can carry that this file reads itself.
type wire struct {
	ID    *int   `json:"id"`
	OK    bool   `json:"ok"`
	Error string `json:"error"`
	Event string `json:"event"`
	Data  []byte `json:"data"`
	Bytes int    `json:"bytes"`
	Frame uint64 `json:"frame"`

	Stream   string `json:"stream"`
	Frames   int    `json:"frames"`
	Rate     int    `json:"rate"`
	Channels int    `json:"channels"`
}

// Dial connects to the app at path. The error is ErrNotRunning if none is there.
func Dial(path string) (*Client, error) {
	return dialWithin(path, refusedGrace, 0, 0)
}

// dialWithin keeps trying for as long as patience lasts, or until the socket's file has
// been gone for missingPatience, which usually means the app quit. It stops early if pid,
// the process expected to come back, dies meanwhile.
func dialWithin(path string, patience, missingPatience time.Duration, pid int) (*Client, error) {
	start := time.Now()
	// When the file went. A boot replacing the socket removes it for a moment, which may
	// come long after the dialling began.
	var missingSince time.Time
	for {
		c, err := dialOnce(path)
		if err == nil || !errors.Is(err, ErrNotRunning) {
			return c, err
		}
		now := time.Now()
		if !errors.Is(err, fs.ErrNotExist) {
			missingSince = time.Time{}
		} else if missingSince.IsZero() {
			missingSince = now
		}
		gone := !missingSince.IsZero() && now.Sub(missingSince) >= missingPatience
		if now.Sub(start) >= patience || !alive(pid) || gone {
			return nil, ErrNotRunning
		}
		time.Sleep(dialPause)
	}
}

// alive says whether the process exists. A restart keeps its pid, so this tells one from a
// crash that left the socket's file behind. An app that gave no pid counts as alive.
func alive(pid int) bool {
	return pid <= 0 || !errors.Is(syscall.Kill(pid, 0), syscall.ESRCH)
}

func dialOnce(path string) (*Client, error) {
	conn, err := net.Dial("unix", path)
	if err != nil {
		if errors.Is(err, fs.ErrNotExist) || errors.Is(err, syscall.ECONNREFUSED) {
			return nil, fmt.Errorf("%w: %w", ErrNotRunning, err)
		}
		return nil, err
	}
	c := &Client{conn: conn, reader: bufio.NewReader(conn), path: path}
	// A listener that's stopped still accepts, so hello can't wait for good.
	if err := conn.SetDeadline(time.Now().Add(helloGrace)); err != nil {
		conn.Close()
		return nil, err
	}
	if err := c.Call("hello", nil, &c.Hello); err != nil {
		conn.Close()
		if errors.Is(err, ErrStopped) {
			return nil, fmt.Errorf("%w: %w", ErrNotRunning, err)
		}
		return nil, err
	}
	if err := conn.SetDeadline(time.Time{}); err != nil {
		conn.Close()
		return nil, err
	}
	if c.Hello.Protocol != Protocol {
		conn.Close()
		return nil, fmt.Errorf("the app speaks protocol %d and this preflash speaks %d: rebuild one of them", c.Hello.Protocol, Protocol)
	}
	return c, nil
}

// Await waits up to patience for an app to answer at path, or until the process pid dies.
// The socket's file may not exist yet, and a stale one may still be there.
func Await(path string, patience time.Duration, pid int) (*Client, error) {
	return dialWithin(path, patience, patience, pid)
}

// SetDeadline limits the calls to come, as net.Conn.SetDeadline does. The zero time clears
// it. A call that runs into it wraps ErrStopped, and the connection is no use after that.
func (c *Client) SetDeadline(t time.Time) error { return c.conn.SetDeadline(t) }

// Close ends the connection, leaving the app running.
func (c *Client) Close() error { return c.conn.Close() }

// Call sends one request and waits for its reply, which it decodes into reply if that
// isn't nil. Events that arrive first wait for Next.
func (c *Client) Call(op string, fields map[string]any, reply any) error {
	c.lastID++
	request := map[string]any{"id": c.lastID, "op": op}
	for name, value := range fields {
		request[name] = value
	}
	line, err := json.Marshal(request)
	if err != nil {
		return err
	}
	if _, err := c.conn.Write(append(line, '\n')); err != nil {
		return fmt.Errorf("%w: %w", ErrStopped, err)
	}
	for {
		raw, message, err := c.readLine()
		if err != nil {
			return err
		}
		if message.ID == nil {
			if message.Event != "" {
				c.pending = append(c.pending, message.event(raw))
				continue
			}
			// The app couldn't tie its complaint to a request.
			return replyError(message)
		}
		if *message.ID != c.lastID {
			continue
		}
		if !message.OK {
			return replyError(message)
		}
		if reply == nil {
			return nil
		}
		return json.Unmarshal(raw, reply)
	}
}

func replyError(message wire) error {
	if message.Error == "" {
		return errors.New("the app sent a line this preflash doesn't understand")
	}
	return errors.New(message.Error)
}

// event reads a message that has an event in it. A trace row's fields sit beside the event's
// name, so they come from the raw line.
func (w wire) event(raw []byte) Event {
	e := Event{Kind: w.Event, Data: w.Data, Bytes: w.Bytes, Frame: w.Frame, Stream: w.Stream, Frames: w.Frames}
	switch w.Event {
	case "audio_format":
		e.Audio = AudioEvent{Rate: w.Rate, Channels: w.Channels}
	case "audio":
		// Data is base64 of little-endian int16; readLine has already checked its length.
		e.Data = nil
		e.Audio.Samples = make([]int16, len(w.Data)/2)
		for i := range e.Audio.Samples {
			e.Audio.Samples[i] = int16(binary.LittleEndian.Uint16(w.Data[2*i:]))
		}
	case "audio_stop":
		e.Audio.Stop = true
	}
	if w.Event == "trace" {
		// Numbers and strings that don't fit leave a row with less in it, which is all
		// a client of a newer app can expect.
		json.Unmarshal(raw, &e.Trace)
	}
	return e
}

// Next waits for the next event. The error wraps ErrStopped once the app has gone.
func (c *Client) Next() (Event, error) {
	if len(c.pending) > 0 {
		next := c.pending[0]
		c.pending = c.pending[1:]
		return next, nil
	}
	for {
		raw, message, err := c.readLine()
		if err != nil {
			return Event{}, err
		}
		if message.Event != "" {
			return message.event(raw), nil
		}
	}
}

func (c *Client) readLine() ([]byte, wire, error) {
	raw, err := c.reader.ReadBytes('\n')
	if err != nil {
		return nil, wire{}, fmt.Errorf("%w: %w", ErrStopped, err)
	}
	var message wire
	if err := json.Unmarshal(raw, &message); err != nil {
		return nil, wire{}, fmt.Errorf("a bad line from the app: %w", err)
	}
	if message.Event == "audio" && len(message.Data)%2 != 0 {
		return nil, wire{}, errors.New("a bad line from the app: audio data is not whole samples")
	}
	return raw, message, nil
}

// Status asks for the app's state.
func (c *Client) Status() (Status, error) {
	var status Status
	err := c.Call("status", nil, &status)
	return status, err
}

// Send adds one line to the app's console queue. It doesn't wait for the line to run.
func (c *Client) Send(line string) error {
	return c.Call("send", map[string]any{"line": line}, nil)
}

// Subscribe starts the named streams, each replaying what it has kept first.
func (c *Client) Subscribe(streams ...string) error {
	return c.Call("subscribe", map[string]any{"streams": streams}, nil)
}

// Frame fetches what the panel shows.
func (c *Client) Frame() (Frame, error) {
	var frame Frame
	err := c.Call("frame", nil, &frame)
	return frame, err
}

// Touch presses the panel for ms and returns after the release.
func (c *Client) Touch(x, y, ms int) error {
	return c.Call("touch", map[string]any{"x": x, "y": y, "ms": ms}, nil)
}

// TouchDefault presses the panel for the app's default time.
func (c *Client) TouchDefault(x, y int) error {
	return c.Call("touch", map[string]any{"x": x, "y": y}, nil)
}

// Pointer moves, presses or lets go of the panel's pointer and returns at once, in the panel's
// own coordinates. Points off the panel land on its nearest edge.
func (c *Client) Pointer(x, y int, down bool) error {
	return c.Call("pointer", map[string]any{"x": x, "y": y, "down": down}, nil)
}

// Button presses ("press"), lets go of ("release") or taps ("tap") one of the board's
// buttons by name. A tap holds the button for ms and returns after ms, letting go unless the
// button was already held or the run was cut off. Letting go of RST resets the app, which
// answers before it goes.
func (c *Client) Button(name, action string, ms int) error {
	fields := map[string]any{"name": name, "action": action}
	if action == "tap" {
		fields["ms"] = ms
	}
	return c.Call("button", fields, nil)
}

// Quit stops the app and returns once it has gone. A quit that lands just as a restart
// execs is lost, with or without its reply, so a hang-up isn't proof: the new boot gets as
// long as a restart can take to answer, and is asked again. Quitting removes the socket,
// and a dead process can't come back, so neither of those waits.
func (c *Client) Quit() error {
	for try := 0; ; try++ {
		err := c.Call("quit", nil, nil)
		if err != nil && !errors.Is(err, ErrStopped) {
			return err
		}
		if err == nil {
			if err := c.WaitForExit(quitGrace); err != nil {
				return err
			}
		}
		next, err := dialWithin(c.path, restartGrace, replaceGrace, c.Hello.PID)
		if errors.Is(err, ErrNotRunning) {
			return nil
		}
		if err != nil {
			return err
		}
		if try == quitTries {
			next.Close()
			return errors.New("the app is still running")
		}
		c.conn.Close()
		*c = *next
	}
}

// WaitForExit returns when the app hangs up, or with an error if it hasn't in time.
func (c *Client) WaitForExit(patience time.Duration) error {
	if err := c.conn.SetReadDeadline(time.Now().Add(patience)); err != nil {
		return err
	}
	_, err := io.Copy(io.Discard, c.reader)
	var timeout net.Error
	if errors.As(err, &timeout) && timeout.Timeout() {
		return errors.New("the app is still running")
	}
	return nil
}

// Follow writes the serial stream to out, starting with what the app has kept, and keeps
// on through restarts. It returns nil when the app stops, and warn hears about any output
// lost to a reader too slow to keep up.
func Follow(path string, out io.Writer, warn func(string)) error {
	return Watch(path, Watcher{
		Serial: func(data []byte) error {
			_, err := out.Write(data)
			return err
		},
		Dropped: func(n int) {
			warn(fmt.Sprintf("%d bytes of serial were dropped because this reader fell behind", n))
		},
	})
}

// Watcher hears what happens on an app's stream. Any of these can be nil. Watch doesn't pass
// "frames" events on, so follow frames with Client.Subscribe and Client.Next instead.
type Watcher struct {
	Connected  func(Hello)        // a boot answered
	Serial     func([]byte) error // the next bytes of the stream
	Dropped    func(int)          // this many bytes went because the reader fell behind
	Restarting func()             // the app said it's restarting
	Trace      func(TraceRecord)  // the next trace record
	Streams    []string           // what to subscribe to, serial if it names none
	Stop       <-chan struct{}    // closing this ends the watch, nil if it runs to the end
}

func (w Watcher) stopped() bool {
	select {
	case <-w.Stop:
		return true
	default:
		return false
	}
}

func (w Watcher) streams() []string {
	if len(w.Streams) == 0 {
		return []string{"serial"}
	}
	return w.Streams
}

// Watch subscribes to the watcher's streams and follows them through restarts, starting with
// what the app has kept. It returns nil when the app stops or the watcher's Stop closes.
func Watch(path string, w Watcher) error {
	c, err := Dial(path)
	if err != nil {
		return err
	}
	for {
		if w.Connected != nil {
			w.Connected(c.Hello)
		}
		// Closing the connection is what gets a read to return.
		done := make(chan struct{})
		go func(c *Client) {
			select {
			case <-w.Stop:
				c.Close()
			case <-done:
			}
		}(c)
		restarting, err := watchOne(c, w)
		close(done)
		pid := c.Hello.PID
		c.Close()
		switch {
		case w.stopped():
			return nil
		case err != nil:
			return err
		case restarting:
			if c, err = dialWithin(path, restartGrace, restartGrace, pid); errors.Is(err, ErrNotRunning) {
				// A quit can overtake the restart, and it removes the socket. A crash doesn't.
				if _, missing := os.Stat(path); errors.Is(missing, fs.ErrNotExist) {
					return nil
				}
				return ErrStopped
			}
			if err != nil {
				return err
			}
		default:
			// A writer stuck on this reader can lose the restarting event at the exec, so
			// a hang-up from a live process may be a restart. A quit removes the socket.
			if c, err = dialWithin(path, restartGrace, replaceGrace, pid); errors.Is(err, ErrNotRunning) {
				return nil
			}
			if err != nil {
				return err
			}
		}
	}
}

// watchOne covers one boot, saying whether it ended in a restart. The event comes ahead
// of any serial still queued, so this reads on to the hang-up.
func watchOne(c *Client, w Watcher) (bool, error) {
	// An app that stops here can still have said it's restarting, so the loop looks.
	if err := c.Subscribe(w.streams()...); err != nil && !errors.Is(err, ErrStopped) {
		return false, err
	}
	restarting := false
	for {
		event, err := c.Next()
		if errors.Is(err, ErrStopped) {
			return restarting, nil
		}
		if err != nil {
			return false, err
		}
		switch event.Kind {
		case "serial":
			if w.Serial != nil {
				if err := w.Serial(event.Data); err != nil {
					return false, err
				}
			}
		case "dropped":
			if event.Stream == "" && w.Dropped != nil {
				w.Dropped(event.Bytes)
			}
		case "restarting":
			restarting = true
			if w.Restarting != nil {
				w.Restarting()
			}
		case "trace":
			if w.Trace != nil {
				w.Trace(event.Trace)
			}
		}
	}
}
