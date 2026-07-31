// Package deej provides a machine-side client that pairs with an Arduino
// chip to form a tactile, physical volume control system/
package deej

import (
	"errors"
	"fmt"
	"os"
	"time"

	"go.uber.org/zap"

	"github.com/omriharel/deej/pkg/deej/util"
)

const (

	// when this is set to anything, deej won't use a tray icon
	envNoTray = "DEEJ_NO_TRAY_ICON"
)

// Deej is the main entity managing access to all sub-components
type Deej struct {
	logger    *zap.SugaredLogger
	notifier  Notifier
	config    *CanonicalConfig
	serial    *SerialIO
	websocket *WebsocketIO
	sessions  *sessionMap

	stopChannel chan bool
	version     string
	verbose     bool

	inputModeAtStart string
}

// NewDeej creates a Deej instance
func NewDeej(logger *zap.SugaredLogger, verbose bool) (*Deej, error) {
	logger = logger.Named("deej")

	notifier, err := NewToastNotifier(logger)
	if err != nil {
		logger.Errorw("Failed to create ToastNotifier", "error", err)
		return nil, fmt.Errorf("create new ToastNotifier: %w", err)
	}

	config, err := NewConfig(logger, notifier)
	if err != nil {
		logger.Errorw("Failed to create Config", "error", err)
		return nil, fmt.Errorf("create new Config: %w", err)
	}

	d := &Deej{
		logger:      logger,
		notifier:    notifier,
		config:      config,
		stopChannel: make(chan bool),
		verbose:     verbose,
	}

	serial, err := NewSerialIO(d, logger)
	if err != nil {
		logger.Errorw("Failed to create SerialIO", "error", err)
		return nil, fmt.Errorf("create new SerialIO: %w", err)
	}

	d.serial = serial

	websocket, err := NewWebsocketIO(d, logger)
	if err != nil {
		logger.Errorw("Failed to create WebsocketIO", "error", err)
		return nil, fmt.Errorf("create new WebsocketIO: %w", err)
	}

	d.websocket = websocket

	sessionFinder, err := newSessionFinder(logger)
	if err != nil {
		logger.Errorw("Failed to create SessionFinder", "error", err)
		return nil, fmt.Errorf("create new SessionFinder: %w", err)
	}

	sessions, err := newSessionMap(d, logger, sessionFinder)
	if err != nil {
		logger.Errorw("Failed to create sessionMap", "error", err)
		return nil, fmt.Errorf("create new sessionMap: %w", err)
	}

	d.sessions = sessions

	logger.Debug("Created deej instance")

	return d, nil
}

// Initialize sets up components and starts to run in the background
func (d *Deej) Initialize() error {
	d.logger.Debug("Initializing")

	// load the config for the first time
	if err := d.config.Load(); err != nil {
		d.logger.Errorw("Failed to load config during initialization", "error", err)
		return fmt.Errorf("load config during init: %w", err)
	}

	// initialize the session map. the windows audio graph is transient (wireless
	// headsets, endpoint churn) and can intermittently fail session activation,
	// so retry acquisition briefly before giving up
	if err := d.sessions.initialize(); err != nil {
		var retryErr error

		for attempt := 1; attempt <= 3; attempt++ {
			<-time.After(time.Duration(attempt) * 500 * time.Millisecond)

			d.logger.Debugw("Retrying session map initialization", "attempt", attempt)

			if retryErr = d.sessions.retryGetSessions(); retryErr == nil {
				break
			}
		}

		if retryErr != nil {
			d.logger.Errorw("Failed to initialize session map", "error", retryErr, "initialError", err)
			return fmt.Errorf("init session map: %w", retryErr)
		}

		d.logger.Warn("Session map initialized after transient failure")
	}

	// decide whether to run with/without tray
	if _, noTraySet := os.LookupEnv(envNoTray); noTraySet {

		d.logger.Debugw("Running without tray icon", "reason", "envvar set")

		// run in main thread while waiting on ctrl+C
		d.setupInterruptHandler()
		d.run()

	} else {
		d.setupInterruptHandler()
		d.initializeTray(d.run)
	}

	return nil
}

// SetVersion causes deej to add a version string to its tray menu if called before Initialize
func (d *Deej) SetVersion(version string) {
	d.version = version
}

// Verbose returns a boolean indicating whether deej is running in verbose mode
func (d *Deej) Verbose() bool {
	return d.verbose
}

func (d *Deej) setupInterruptHandler() {
	interruptChannel := util.SetupCloseHandler()

	go func() {
		signal := <-interruptChannel
		d.logger.Debugw("Interrupted", "signal", signal)
		d.signalStop()
	}()
}

func (d *Deej) run() {
	d.logger.Info("Run loop starting")

	// watch the config file for changes
	go d.config.WatchConfigFileChanges()

	// remember the input mode we started with, so we can detect live switches
	d.inputModeAtStart = d.config.InputMode

	d.startInputSources()

	// live-switch input sources when the config's input_mode changes
	go func() {
		configReloadedChannel := d.config.SubscribeToChanges()

		for {
			select {
			case <-configReloadedChannel:
				if d.config.InputMode != d.inputModeAtStart {
					d.logger.Infow("Detected input mode change, restarting input sources",
						"from", d.inputModeAtStart, "to", d.config.InputMode)

					d.serial.Stop()
					d.websocket.Stop()

					d.startInputSources()

					d.inputModeAtStart = d.config.InputMode
				}
			}
		}
	}()

	// wait until stopped (gracefully)
	<-d.stopChannel
	d.logger.Debug("Stop channel signaled, terminating")

	if err := d.stop(); err != nil {
		d.logger.Warnw("Failed to stop deej", "error", err)
		os.Exit(1)
	} else {
		// exit with 0
		os.Exit(0)
	}
}

// activeInputSources returns the input sources active under the current input_mode
func (d *Deej) activeInputSources() []sliderEventSource {
	switch d.config.InputMode {
	case "serial":
		return []sliderEventSource{d.serial}
	case "websocket":
		return []sliderEventSource{d.websocket}
	case "both":
		return []sliderEventSource{d.serial, d.websocket}
	default:
		return []sliderEventSource{d.websocket}
	}
}

// startInputSources starts whichever input sources are active under the current input_mode
func (d *Deej) startInputSources() {
	mode := d.config.InputMode

	if mode == "serial" || mode == "both" {
		// connect to the arduino for the first time
		go func() {
			if err := d.serial.Start(); err != nil {
				d.logger.Warnw("Failed to start serial connection", "error", err)

				// If the port is busy, that's because something else is connected - notify and quit
				if errors.Is(err, os.ErrPermission) {
					d.logger.Warnw("Serial port seems busy, notifying user and closing",
						"comPort", d.config.ConnectionInfo.COMPort)

					d.notifier.Notify(fmt.Sprintf("Can't connect to %s!", d.config.ConnectionInfo.COMPort),
						"This serial port is busy, make sure to close any serial monitor or other deej instance.")

					d.signalStop()

					// also notify if the COM port they gave isn't found, maybe their config is wrong
				} else if errors.Is(err, os.ErrNotExist) {
					d.logger.Warnw("Provided COM port seems wrong, notifying user and closing",
						"comPort", d.config.ConnectionInfo.COMPort)

					d.notifier.Notify(fmt.Sprintf("Can't connect to %s!", d.config.ConnectionInfo.COMPort),
						"This serial port doesn't exist, check your configuration and make sure it's set correctly.")

					d.signalStop()
				}
			}
		}()
	}

	if mode == "websocket" || mode == "both" {
		// serve the websocket endpoint for the first time
		go func() {
			if err := d.websocket.Start(); err != nil {
				d.logger.Warnw("Failed to start websocket server", "error", err)
			}
		}()
	}
}

func (d *Deej) signalStop() {
	d.logger.Debug("Signalling stop channel")
	d.stopChannel <- true
}

func (d *Deej) stop() error {
	d.logger.Info("Stopping")

	d.config.StopWatchingConfigFile()
	d.serial.Stop()
	d.websocket.Stop()

	// release the session map
	if err := d.sessions.release(); err != nil {
		d.logger.Errorw("Failed to release session map", "error", err)
		return fmt.Errorf("release session map: %w", err)
	}

	d.stopTray()

	// attempt to sync on exit - this won't necessarily work but can't harm
	d.logger.Sync()

	return nil
}
