package xplane

import (
	"testing"
	"time"

	"github.com/stretchr/testify/assert"
)

// simulateKnob feeds clicks with the given gaps (ms) and directions through the
// acceleration logic and returns the multiplier applied to each click.
func simulateKnob(gapsMs []int, directions []int) []float64 {
	var (
		streak        int
		lastTime      time.Time
		lastDirection int
		now           = time.Unix(1000, 0)
		out           []float64
	)
	for i, gap := range gapsMs {
		now = now.Add(time.Duration(gap) * time.Millisecond)
		streak = nextKnobFastStreak(streak, lastTime, now, lastDirection, directions[i])
		out = append(out, knobMultiplier(streak))
		lastTime = now
		lastDirection = directions[i]
	}
	return out
}

func repeat(v, n int) []int {
	s := make([]int, n)
	for i := range s {
		s[i] = v
	}
	return s
}

func TestKnobSlowTurnIsAlwaysOneUnit(t *testing.T) {
	got := simulateKnob(repeat(250, 10), repeat(1, 10))
	for _, m := range got {
		assert.Equal(t, 1.0, m)
	}
}

func TestKnobSingleQuickClickDoesNotJump(t *testing.T) {
	// slow, slow, one quick click, slow: the quick click must stay at 1x
	got := simulateKnob([]int{0, 300, 50, 300}, repeat(1, 4))
	assert.Equal(t, []float64{1, 1, 1, 1}, got)
}

func TestKnobSustainedFastTurnAcceleratesGradually(t *testing.T) {
	got := simulateKnob(repeat(50, 12), repeat(1, 12))
	assert.Equal(t, []float64{1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3}, got)
}

func TestKnobDirectionReversalResetsAcceleration(t *testing.T) {
	dirs := append(repeat(1, 10), -1, -1)
	got := simulateKnob(repeat(50, 12), dirs)
	assert.Equal(t, 3.0, got[9])
	assert.Equal(t, 1.0, got[10])
	assert.Equal(t, 1.0, got[11])
}

func TestKnobPauseResetsAcceleration(t *testing.T) {
	gaps := append(repeat(50, 10), 400, 50)
	got := simulateKnob(gaps, repeat(1, 12))
	assert.Equal(t, 3.0, got[9])
	assert.Equal(t, 1.0, got[10])
	assert.Equal(t, 1.0, got[11])
}
