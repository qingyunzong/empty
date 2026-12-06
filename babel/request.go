package babel

import (
	"net/netip"
	"sort"
	"time"
)

// RequestKey suppresses redundant seqno requests for one source.  RFC 8966
// compares the newly requested seqno against the most recent one and suppresses
// requests that are not strictly larger modulo 2^16.
type RequestKey struct {
	Prefix   netip.Prefix
	RouterID RouterID
}

type requestCacheEntry struct {
	SeqNo     SeqNo
	ExpiresAt time.Time
}

// SeqNoRequestCache is a bounded replay/duplicate-suppression cache.
type SeqNoRequestCache struct {
	TTL     time.Duration
	MaxSize int
	Items   map[RequestKey]requestCacheEntry
}

// NewSeqNoRequestCache creates a cache.  A non-positive TTL selects 10s; a
// non-positive size selects 256 entries.
func NewSeqNoRequestCache(ttl time.Duration, maxSize int) *SeqNoRequestCache {
	if ttl <= 0 {
		ttl = 10 * time.Second
	}
	if maxSize <= 0 {
		maxSize = 256
	}
	return &SeqNoRequestCache{TTL: ttl, MaxSize: maxSize, Items: make(map[RequestKey]requestCacheEntry)}
}

// Redundant reports whether req repeats a request that is still in the cache
// and has not been superseded by a strictly newer seqno.
func (c *SeqNoRequestCache) Redundant(now time.Time, req SeqNoRequest) bool {
	if c == nil {
		return false
	}
	key := RequestKey{Prefix: req.Prefix, RouterID: req.RouterID}
	entry, ok := c.Items[key]
	if !ok || now.After(entry.ExpiresAt) {
		if ok {
			delete(c.Items, key)
		}
		return false
	}
	return !SeqNoGreater(req.SeqNo, entry.SeqNo)
}

// Mark records a request and refreshes its expiry.
func (c *SeqNoRequestCache) Mark(now time.Time, req SeqNoRequest) {
	if c == nil {
		return
	}
	if c.Items == nil {
		c.Items = make(map[RequestKey]requestCacheEntry)
	}
	key := RequestKey{Prefix: req.Prefix, RouterID: req.RouterID}
	entry, ok := c.Items[key]
	if !ok || SeqNoGreater(req.SeqNo, entry.SeqNo) || now.After(entry.ExpiresAt) {
		c.Items[key] = requestCacheEntry{SeqNo: req.SeqNo, ExpiresAt: now.Add(c.TTL)}
	} else {
		entry.ExpiresAt = now.Add(c.TTL)
		c.Items[key] = entry
	}
	c.trim(now)
}

func (c *SeqNoRequestCache) trim(now time.Time) {
	if c.MaxSize <= 0 || len(c.Items) <= c.MaxSize {
		return
	}
	type pair struct {
		key RequestKey
		at  time.Time
	}
	all := make([]pair, 0, len(c.Items))
	for key, entry := range c.Items {
		all = append(all, pair{key: key, at: entry.ExpiresAt})
	}
	sort.Slice(all, func(i, j int) bool { return all[i].at.Before(all[j].at) })
	for i := 0; i < len(all)-c.MaxSize; i++ {
		delete(c.Items, all[i].key)
	}
}

// Clean removes expired entries.
func (c *SeqNoRequestCache) Clean(now time.Time) {
	if c == nil {
		return
	}
	for key, entry := range c.Items {
		if now.After(entry.ExpiresAt) {
			delete(c.Items, key)
		}
	}
}

// PendingSeqNoRequest is an outstanding request originated or forwarded by a
// node.
type PendingSeqNoRequest struct {
	Prefix    netip.Prefix
	RouterID  RouterID
	SeqNo     SeqNo
	Neighbor  netip.Addr
	Target    netip.Addr
	Attempts  int
	CreatedAt time.Time
	ExpiresAt time.Time
}

// PendingRequestTable is indexed by (prefix, router-id).
type PendingRequestTable struct {
	Items map[RequestKey]*PendingSeqNoRequest
}

// NewPendingRequestTable creates an empty pending-request table.
func NewPendingRequestTable() *PendingRequestTable {
	return &PendingRequestTable{Items: make(map[RequestKey]*PendingSeqNoRequest)}
}

// Contains reports whether an unsatisfied request exists for key.
func (t *PendingRequestTable) Contains(key SourceKey) bool {
	if t == nil {
		return false
	}
	_, ok := t.Items[RequestKey{Prefix: key.Prefix, RouterID: key.RouterID}]
	return ok
}

// Get returns a pending request.
func (t *PendingRequestTable) Get(prefix netip.Prefix, id RouterID) *PendingSeqNoRequest {
	if t == nil {
		return nil
	}
	return t.Items[RequestKey{Prefix: prefix, RouterID: id}]
}

// Put inserts a pending request.
func (t *PendingRequestTable) Put(p *PendingSeqNoRequest) {
	if t.Items == nil {
		t.Items = make(map[RequestKey]*PendingSeqNoRequest)
	}
	t.Items[RequestKey{Prefix: p.Prefix, RouterID: p.RouterID}] = p
}

// Delete removes a request, e.g. after a satisfying update arrives.
func (t *PendingRequestTable) Delete(prefix netip.Prefix, id RouterID) {
	if t == nil {
		return
	}
	delete(t.Items, RequestKey{Prefix: prefix, RouterID: id})
}

// Clean removes expired entries and returns the affected keys.
func (t *PendingRequestTable) Clean(now time.Time) []RequestKey {
	if t == nil {
		return nil
	}
	expired := make([]RequestKey, 0)
	for key, p := range t.Items {
		if now.After(p.ExpiresAt) {
			delete(t.Items, key)
			expired = append(expired, key)
		}
	}
	sort.Slice(expired, func(i, j int) bool {
		if expired[i].Prefix.String() != expired[j].Prefix.String() {
			return expired[i].Prefix.String() < expired[j].Prefix.String()
		}
		return expired[i].RouterID.String() < expired[j].RouterID.String()
	})
	return expired
}

// RequestAction is a seqno request destined for one neighbour.  Sending is
// deliberately left to the caller's transport/event loop.
type RequestAction struct {
	Request SeqNoRequest
	From    netip.Addr
	To      netip.Addr
}

// RequestHandling is the result of processing a received Seqno Request.
type RequestHandling struct {
	Responded  bool
	Suppressed bool
	Updates    []Update
	Forward    *RequestAction
}

// HandleSeqNoRequest processes a Seqno Request at this node.  If this node is
// the requested source it increments its seqno by at most one and returns the
// fresh Update.  Otherwise the request is forwarded, hop-by-hop, along a
// reverse route; duplicate/replayed requests are suppressed.
func (r *Router) HandleSeqNoRequest(now time.Time, from netip.Addr, req SeqNoRequest) RequestHandling {
	r.Now = now
	if req.HopCount == 0 || !req.Prefix.IsValid() {
		return RequestHandling{Suppressed: true}
	}
	req.Prefix = req.Prefix.Masked()
	if req.RouterID == r.ID {
		if SeqNoGreater(req.SeqNo, r.SeqNo) {
			r.IncrementSeqNo()
		}
		interval := r.Config.DefaultUpdateInterval
		updates := make([]Update, 0, 1)
		if _, local := r.LocalPrefixes[req.Prefix.Masked()]; local {
			updates = append(updates, Update{
				AE:          encodingForPrefix(req.Prefix),
				Flags:       UpdatePrefixFlag,
				Prefix:      req.Prefix.Masked(),
				Interval:    interval,
				SeqNo:       r.SeqNo,
				Metric:      0,
				RouterID:    r.ID,
				HasRouterID: true,
			})
		}
		r.Pending.Delete(req.Prefix.Masked(), req.RouterID)
		return RequestHandling{Responded: true, Updates: updates}
	}
	if r.Cache != nil && r.Cache.Redundant(now, req) {
		return RequestHandling{Suppressed: true}
	}
	if req.HopCount <= 1 {
		return RequestHandling{Suppressed: true}
	}
	to, ok := r.reversePath(req.Prefix.Masked(), req.RouterID, from)
	if !ok {
		return RequestHandling{Suppressed: true}
	}
	next := req
	next.HopCount--
	r.Cache.Mark(now, next)
	r.Pending.Put(&PendingSeqNoRequest{
		Prefix:    next.Prefix.Masked(),
		RouterID:  next.RouterID,
		SeqNo:     next.SeqNo,
		Neighbor:  from,
		Target:    to,
		Attempts:  1,
		CreatedAt: now,
		ExpiresAt: now.Add(r.Cache.TTL),
	})
	return RequestHandling{
		Forward: &RequestAction{Request: next, From: from, To: to},
	}
}
