package deej

import (
	"testing"

	"go.uber.org/zap"
)

func newTestSliderLineParser(t *testing.T) *sliderLineParser {
	t.Helper()

	return newSliderLineParser(zap.NewNop().Sugar(), &CanonicalConfig{
		InvertSliders:       false,
		NoiseReductionLevel: "default",
	}, false)
}

// collectEvents consumes from the parser's subscription until numEvents have
// arrived (or the channel closes), then returns them
func collectEvents(t *testing.T, ch chan SliderMoveEvent, numEvents int) []SliderMoveEvent {
	t.Helper()

	events := []SliderMoveEvent{}
	for len(events) < numEvents {
		event, ok := <-ch
		if !ok {
			t.Fatalf("subscription channel closed after %d events, expected %d", len(events), numEvents)
		}
		events = append(events, event)
	}

	return events
}

func TestSliderLineParserStandardCRLFLine(t *testing.T) {
	parser := newTestSliderLineParser(t)
	ch := parser.subscribe()

	// handleLine delivers events synchronously to its (unbuffered) subscribers,
	// so it must run in a goroutine while the test consumes from the channel
	go parser.handleLine("512|512|512|512|512|512\r\n")

	events := collectEvents(t, ch, 6)
	if len(events) != 6 {
		t.Fatalf("expected 6 events, got %d", len(events))
	}

	for idx, event := range events {
		if event.SliderID != idx {
			t.Errorf("expected SliderID %d, got %d", idx, event.SliderID)
		}
		if event.PercentValue != 0.50 {
			t.Errorf("expected PercentValue 0.50 for slider %d, got %f", idx, event.PercentValue)
		}
	}
}

func TestSliderLineParserWebsocketNoNewline(t *testing.T) {
	parser := newTestSliderLineParser(t)
	ch := parser.subscribe()

	go parser.handleLine("10|20")

	events := collectEvents(t, ch, 2)
	if len(events) != 2 {
		t.Fatalf("expected 2 events, got %d", len(events))
	}

	// 10/1023 = 0.00977... -> 0.00, 20/1023 = 0.01955... -> 0.01
	if events[0].PercentValue != 0.00 {
		t.Errorf("expected PercentValue 0.00 for slider 0, got %f", events[0].PercentValue)
	}
	if events[1].PercentValue != 0.01 {
		t.Errorf("expected PercentValue 0.01 for slider 1, got %f", events[1].PercentValue)
	}
}

func TestSliderLineParserBareLF(t *testing.T) {
	parser := newTestSliderLineParser(t)
	ch := parser.subscribe()

	go parser.handleLine("512|512\n")

	events := collectEvents(t, ch, 2)
	if len(events) != 2 {
		t.Fatalf("expected 2 events, got %d", len(events))
	}
}

func TestSliderLineParserRejectsNonNumeric(t *testing.T) {
	parser := newTestSliderLineParser(t)
	ch := parser.subscribe()

	go parser.handleLine("abc|123")

	select {
	case event := <-ch:
		t.Fatalf("expected no events, got %+v", event)
	default:
	}
}

func TestSliderLineParserRejectsMalformedFirstValue(t *testing.T) {
	parser := newTestSliderLineParser(t)
	ch := parser.subscribe()

	go parser.handleLine("4558|925|41")

	select {
	case event := <-ch:
		t.Fatalf("expected no events, got %+v", event)
	default:
	}
}

func TestSliderLineParserDedupesIdenticalLines(t *testing.T) {
	parser := newTestSliderLineParser(t)
	ch := parser.subscribe()

	go parser.handleLine("512|512\r\n")
	collectEvents(t, ch, 2)

	go parser.handleLine("512|512\r\n")

	select {
	case event := <-ch:
		t.Fatalf("expected no events from duplicate line, got %+v", event)
	default:
	}
}

func TestSliderLineParserPercentLine(t *testing.T) {
	parser := newTestSliderLineParser(t)
	ch := parser.subscribe()

	go parser.handleLine("p50|50|50|50|50|50")

	events := collectEvents(t, ch, 6)
	for idx, event := range events {
		if event.SliderID != idx {
			t.Errorf("expected SliderID %d, got %d", idx, event.SliderID)
		}
		if event.PercentValue != 0.50 {
			t.Errorf("expected PercentValue 0.50 for slider %d, got %f", idx, event.PercentValue)
		}
	}
}

// exact percentage values must reach Windows unrounded - this is the case that
// the old 0-1023 encoding got wrong (4% -> 40/1023 = 0.039 -> floored to 3%)
func TestSliderLineParserPercentExactValues(t *testing.T) {
	parser := newTestSliderLineParser(t)
	ch := parser.subscribe()

	go parser.handleLine("p4|2\r\n")

	events := collectEvents(t, ch, 2)
	if events[0].PercentValue != 0.04 {
		t.Errorf("expected exact 0.04 for 4%%, got %f", events[0].PercentValue)
	}
	if events[1].PercentValue != 0.02 {
		t.Errorf("expected exact 0.02 for 2%%, got %f", events[1].PercentValue)
	}
}

// 2%% steps must each produce an event - the noise reduction threshold would
// swallow them on raw lines (0.02 < 0.025)
func TestSliderLineParserPercentSmallStepsFire(t *testing.T) {
	parser := newTestSliderLineParser(t)
	ch := parser.subscribe()

	go parser.handleLine("p4|4")
	collectEvents(t, ch, 2)

	go parser.handleLine("p6|4")

	events := collectEvents(t, ch, 1)
	if events[0].SliderID != 0 {
		t.Errorf("expected event for slider 0, got slider %d", events[0].SliderID)
	}
	if events[0].PercentValue != 0.06 {
		t.Errorf("expected PercentValue 0.06, got %f", events[0].PercentValue)
	}
}

func TestSliderLineParserPercentRejectsOutOfRange(t *testing.T) {
	parser := newTestSliderLineParser(t)
	ch := parser.subscribe()

	go parser.handleLine("p101|50")

	select {
	case event := <-ch:
		t.Fatalf("expected no events, got %+v", event)
	default:
	}
}

func TestSliderLineParserPercentDedupesIdenticalLines(t *testing.T) {
	parser := newTestSliderLineParser(t)
	ch := parser.subscribe()

	go parser.handleLine("p50|50")
	collectEvents(t, ch, 2)

	go parser.handleLine("p50|50")

	select {
	case event := <-ch:
		t.Fatalf("expected no events from duplicate percent line, got %+v", event)
	default:
	}
}
