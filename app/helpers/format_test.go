package helpers

import "testing"

func TestFormatSpeed(t *testing.T) {
	tests := []struct {
		name string
		rpm  float64
		want string
	}{
		{name: "zero", rpm: 0, want: "0.0 RPM"},
		{name: "subnormal float32", rpm: 1.401298464324817e-45, want: "0.0 RPM"},
		{name: "below deadband", rpm: 0.04, want: "0.0 RPM"},
		{name: "negative", rpm: -1.5, want: "0.0 RPM"},
		{name: "normal speed", rpm: 58.74, want: "58.7 RPM"},
	}

	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			if got := FormatSpeed(tc.rpm); got != tc.want {
				t.Fatalf("FormatSpeed(%v) = %q, want %q", tc.rpm, got, tc.want)
			}
		})
	}
}
