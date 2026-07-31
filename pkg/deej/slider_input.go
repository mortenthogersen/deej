package deej

import (
	"regexp"
	"strconv"
	"strings"

	"go.uber.org/zap"

	"github.com/omriharel/deej/pkg/deej/util"
)

// SliderMoveEvent represents a single slider move captured by deej
type SliderMoveEvent struct {
	SliderID     int
	PercentValue float32
}

// sliderEventSource is any input (serial, websocket) that produces slider move events
type sliderEventSource interface {
	SubscribeToSliderMoveEvents() chan SliderMoveEvent
}

// sliderLineParser parses pipe-delimited slider value lines ("512|512|...")
// coming from any input source, and emits SliderMoveEvent instances to its subscribers.
// it holds per-source dedupe state, so each source must have its own instance.
type sliderLineParser struct {
	logger *zap.SugaredLogger
	config *CanonicalConfig
	verbose bool

	lastKnownNumSliders        int
	currentSliderPercentValues []float32

	sliderMoveConsumers []chan SliderMoveEvent
}

// expectedLinePattern matches a pipe-delimited line of 1-4 digit values ("0".."1023"),
// optionally followed by CRLF, LF, or nothing (websocket messages are length-delimited)
var expectedLinePattern = regexp.MustCompile(`^\d{1,4}(\|\d{1,4})*(\r?\n?)?$`)

func newSliderLineParser(logger *zap.SugaredLogger, config *CanonicalConfig, verbose bool) *sliderLineParser {
	return &sliderLineParser{
		logger:              logger,
		config:              config,
		verbose:             verbose,
		sliderMoveConsumers: []chan SliderMoveEvent{},
	}
}

// subscribe returns an unbuffered channel that receives a SliderMoveEvent
// struct every time a slider moves
func (p *sliderLineParser) subscribe() chan SliderMoveEvent {
	ch := make(chan SliderMoveEvent)
	p.sliderMoveConsumers = append(p.sliderMoveConsumers, ch)

	return ch
}

func (p *sliderLineParser) handleLine(line string) {

	// this function receives an unsanitized line which may end with CRLF, LF, or nothing at all
	// (websocket messages are length-delimited). it may also have garbage instead of
	// deej-formatted values, so we must check for that! just ignore bad ones
	if !expectedLinePattern.MatchString(line) {
		return
	}

	// trim the suffix
	line = strings.TrimRight(line, "\r\n")

	// split on pipe (|), this gives a slice of numerical strings between "0" and "1023"
	splitLine := strings.Split(line, "|")
	numSliders := len(splitLine)

	// update our slider count, if needed - this will send slider move events for all
	if numSliders != p.lastKnownNumSliders {
		p.logger.Infow("Detected sliders", "amount", numSliders)
		p.lastKnownNumSliders = numSliders
		p.currentSliderPercentValues = make([]float32, numSliders)

		// reset everything to be an impossible value to force the slider move event later
		for idx := range p.currentSliderPercentValues {
			p.currentSliderPercentValues[idx] = -1.0
		}
	}

	// for each slider:
	moveEvents := []SliderMoveEvent{}
	for sliderIdx, stringValue := range splitLine {

		// convert string values to integers ("1023" -> 1023)
		number, _ := strconv.Atoi(stringValue)

		// turns out the first line could come out dirty sometimes (i.e. "4558|925|41|643|220")
		// so let's check the first number for correctness just in case
		if sliderIdx == 0 && number > 1023 {
			p.logger.Debugw("Got malformed line, ignoring", "line", line)
			return
		}

		// map the value from raw to a "dirty" float between 0 and 1 (e.g. 0.15451...)
		dirtyFloat := float32(number) / 1023.0

		// normalize it to an actual volume scalar between 0.0 and 1.0 with 2 points of precision
		normalizedScalar := util.NormalizeScalar(dirtyFloat)

		// if sliders are inverted, take the complement of 1.0
		if p.config.InvertSliders {
			normalizedScalar = 1 - normalizedScalar
		}

		// check if it changes the desired state (could just be a jumpy raw slider value)
		if util.SignificantlyDifferent(p.currentSliderPercentValues[sliderIdx], normalizedScalar, p.config.NoiseReductionLevel) {

			// if it does, update the saved value and create a move event
			p.currentSliderPercentValues[sliderIdx] = normalizedScalar

			moveEvents = append(moveEvents, SliderMoveEvent{
				SliderID:     sliderIdx,
				PercentValue: normalizedScalar,
			})

			if p.verbose {
				p.logger.Debugw("Slider moved", "event", moveEvents[len(moveEvents)-1])
			}
		}
	}

	// deliver move events if there are any, towards all potential consumers
	if len(moveEvents) > 0 {
		for _, consumer := range p.sliderMoveConsumers {
			for _, moveEvent := range moveEvents {
				consumer <- moveEvent
			}
		}
	}
}
