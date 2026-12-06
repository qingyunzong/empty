package rpcbalancer

import (
	"fmt"
	"time"
)

func normalizeAddresses(addresses []Address) ([]Address, error) {
	normalized := make([]Address, 0, len(addresses))
	seen := make(map[Address]struct{}, len(addresses))
	for _, address := range addresses {
		if address == "" {
			return nil, fmt.Errorf("%w: empty address", ErrInvalidAddress)
		}
		if _, exists := seen[address]; exists {
			continue
		}
		seen[address] = struct{}{}
		normalized = append(normalized, address)
	}
	return normalized, nil
}

func containsAddress(addresses []Address, target Address) bool {
	for _, address := range addresses {
		if address == target {
			return true
		}
	}
	return false
}

// reconcileSubchannels keeps live Subchannels for addresses that remain in the
// new list. Removed or terminal entries are returned for shutdown/replacement.
func reconcileSubchannels(
	old map[Address]*Subchannel,
	addresses []Address,
	config Config,
	listener StateListener,
) (map[Address]*Subchannel, []*Subchannel, []*Subchannel) {
	next := make(map[Address]*Subchannel, len(addresses))
	removed := make([]*Subchannel, 0)
	added := make([]*Subchannel, 0)

	for _, address := range addresses {
		existing := old[address]
		if existing != nil && existing.State() != StateShutdown {
			next[address] = existing
			continue
		}
		if existing != nil {
			removed = append(removed, existing)
		}

		subchannel := NewSubchannel(SubchannelConfig{
			Address: address,
			Config:  config,
		})
		subchannel.Subscribe(listener)
		next[address] = subchannel
		added = append(added, subchannel)
	}

	for address, subchannel := range old {
		if _, retained := next[address]; !retained {
			removed = append(removed, subchannel)
		}
	}

	return next, removed, added
}

func gracefulShutdownSubchannels(subchannels []*Subchannel, timeout time.Duration) {
	for _, subchannel := range subchannels {
		subchannel.GracefulShutdown(timeout)
	}
}
