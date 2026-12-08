package hessian

import (
	"reflect"
	"time"
)

// Limits bounds every resource a hostile payload can consume. Zero values on
// Config fall back to the defaults; callers may tighten them for a given
// gateway deployment.
type Limits struct {
	// MaxDepth is the maximum nested container/object depth.
	MaxDepth int

	// MaxString caps the decoded length of a reassembled string in bytes.
	MaxString int

	// MaxBinary caps the decoded length of a binary blob in bytes.
	MaxBinary int

	// MaxCollection caps the number of elements in a single list or map.
	MaxCollection int

	// MaxRefs caps the number of reference slots a payload may allocate.
	MaxRefs int

	// MaxClassDefs caps the number of distinct class definitions.
	MaxClassDefs int
}

// Config configures a Decoder. The zero value is valid and uses safe defaults.
type Config struct {
	// Limits bounds decoder resource usage.
	Limits Limits

	// AllowCycles permits shared (acyclic) references but rejects cycles by
	// default. Set true to permit self-referential object graphs; the decoder
	// still tracks every slot and never recurses infinitely.
	AllowCycles bool

	// AllowTrailing permits extra bytes after the top-level value. By default
	// Decode returns ErrTrailingData instead.
	AllowTrailing bool

	// Types maps a Hessian class name to a Go type used when decoding
	// objects. When no mapping exists, objects decode as *Object.
	Types map[string]reflect.Type
}

func defaultLimits() Limits {
	return Limits{
		MaxDepth:      1000,
		MaxString:     16 << 20,
		MaxBinary:     64 << 20,
		MaxCollection: 1 << 20,
		MaxRefs:       1 << 20,
		MaxClassDefs:  1 << 16,
	}
}

func (c Config) withDefaults() Config {
	cfg := Config{
		AllowCycles:   c.AllowCycles,
		AllowTrailing: c.AllowTrailing,
		Types:         c.Types,
	}
	d := defaultLimits()
	l := c.Limits
	pick := func(v, def int) int {
		if v <= 0 {
			return def
		}
		return v
	}
	cfg.Limits = Limits{
		MaxDepth:      pick(l.MaxDepth, d.MaxDepth),
		MaxString:     pick(l.MaxString, d.MaxString),
		MaxBinary:     pick(l.MaxBinary, d.MaxBinary),
		MaxCollection: pick(l.MaxCollection, d.MaxCollection),
		MaxRefs:       pick(l.MaxRefs, d.MaxRefs),
		MaxClassDefs:  pick(l.MaxClassDefs, d.MaxClassDefs),
	}
	return cfg
}

// Object is the generic representation of a Hessian class instance when no Go
// type is registered for its class name. It participates in the reference
// graph like any other value.
type Object struct {
	// Class is the Hessian class name from the class definition.
	Class string

	// Fields holds field values keyed by field name, in definition order.
	Fields map[string]any
}

// ObjectField returns the named field value and whether it was present.
func (o *Object) ObjectField(name string) (any, bool) {
	v, ok := o.Fields[name]
	return v, ok
}

// RegisterType associates a Hessian class name with a Go type for subsequent
// Decoders built from this Config. The type must be a struct or pointer to
// struct.
func (c *Config) RegisterType(className string, typ reflect.Type) {
	if typ == nil {
		return
	}
	for typ.Kind() == reflect.Ptr {
		typ = typ.Elem()
	}
	if typ.Kind() != reflect.Struct {
		return
	}
	if c.Types == nil {
		c.Types = make(map[string]reflect.Type)
	}
	c.Types[className] = typ
}

// timeType is used for reflect-based type switches in the encoder.
var timeType = reflect.TypeOf(time.Time{})
