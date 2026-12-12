package rdb

import (
	"errors"
	"io"
)

// KV and Object are aliases for Entry.
type KV = Entry
type Object = Entry

// Stream is an alias for Decoder.
type Stream = Decoder

// Kind is an alias for EventKind.
type Kind = EventKind

const (
	KindHeader   = EventHeader
	KindAux      = EventAux
	KindSelectDB = EventSelectDB
	KindResizeDB = EventResizeDB
	KindKeyValue = EventKeyValue
	KindFunction = EventFunction
	KindEnd      = EventEnd
)

// NewReader is an alias for NewDecoder.
func NewReader(r io.Reader, opts ...Option) *Decoder { return NewDecoder(r, opts...) }

// New is an alias for NewDecoder.
func New(r io.Reader, opts ...Option) *Decoder { return NewDecoder(r, opts...) }

// Read is an alias for Next.
func (d *Decoder) Read() (Event, error) { return d.Next() }

// ReadEvent is an alias for Next.
func (d *Decoder) ReadEvent() (Event, error) { return d.Next() }

// ReadEntry is an alias for NextEntry.
func (d *Decoder) ReadEntry() (Entry, error) { return d.NextEntry() }

// Decode returns the next key/value object, skipping metadata events.
func (d *Decoder) Decode() (Entry, error) { return d.NextEntry() }

// ForEach consumes the remaining snapshot and invokes fn for every key/value
// object, skipping metadata events.
func (d *Decoder) ForEach(fn func(Entry) error) error {
	if fn == nil {
		return errors.New("rdb: nil ForEach callback")
	}
	for {
		e, err := d.NextEntry()
		if err != nil {
			if errors.Is(err, io.EOF) {
				return nil
			}
			return err
		}
		if err := fn(e); err != nil {
			return err
		}
	}
}

// ReadAll is an alias for DecodeAll.
func ReadAll(r io.Reader, opts ...Option) ([]Entry, error) { return DecodeAll(r, opts...) }

// ParseAll is an alias for DecodeAll.
func ParseAll(r io.Reader, opts ...Option) ([]Entry, error) { return DecodeAll(r, opts...) }

// DecodeReader is an alias for DecodeAll.
func DecodeReader(r io.Reader, opts ...Option) ([]Entry, error) { return DecodeAll(r, opts...) }

// KeyString returns the key as a string.
func (e Entry) KeyString() string { return string(e.Key) }

// ValueString returns the scalar string value as a string.
func (e Entry) ValueString() string { return string(e.Value) }
