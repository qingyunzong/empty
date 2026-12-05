package dhcp4

import "time"

// systemClock is the default failover.Clock used when tests or embedders do
// not inject a controllable clock.
type systemClock struct{}

func (systemClock) Now() time.Time { return time.Now() }
