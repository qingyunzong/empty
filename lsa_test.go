package ospfv3

import (
	"bytes"
	"errors"
	"reflect"
	"testing"
)

func TestLSARoundTrip(t *testing.T) {
	for _, want := range allLSAFixtures(t) {
		raw := mustMarshalLSA(t, want)
		got, err := DecodeLSA(raw)
		if err != nil {
			t.Fatalf("decode %s: %v", want.Header.Type, err)
		}
		raw2, err := got.Marshal()
		if err != nil {
			t.Fatalf("re-marshal %s: %v", want.Header.Type, err)
		}
		if !bytes.Equal(raw, raw2) {
			t.Fatalf("%s did not round-trip canonically:\n got %x\nwant %x",
				want.Header.Type, raw2, raw)
		}
		switch want.Header.Type.FunctionCode() {
		case LSAFunctionRouter:
			if !reflect.DeepEqual(got.Router, want.Router) {
				t.Fatalf("router body mismatch: %#v", got.Router)
			}
		case LSAFunctionNetwork:
			if !reflect.DeepEqual(got.Network, want.Network) {
				t.Fatalf("network body mismatch: %#v", got.Network)
			}
		case LSAFunctionInterAreaRouter:
			if !reflect.DeepEqual(got.InterAreaRouter, want.InterAreaRouter) {
				t.Fatalf("inter-area router body mismatch: %#v", got.InterAreaRouter)
			}
		case LSAFunctionInterAreaPrefix:
			if !reflect.DeepEqual(got.Prefix, want.Prefix) {
				t.Fatalf("inter-area prefix body mismatch: %#v", got.Prefix)
			}
		case LSAFunctionASExternal:
			if !reflect.DeepEqual(got.ASExternal, want.ASExternal) {
				t.Fatalf("AS external body mismatch: %#v", got.ASExternal)
			}
		case LSAFunctionNSSAExternal:
			if !reflect.DeepEqual(got.NSSAExternal, want.NSSAExternal) {
				t.Fatalf("NSSA external body mismatch: %#v", got.NSSAExternal)
			}
		case LSAFunctionLinkLocal:
			if !reflect.DeepEqual(got.LinkLocal, want.LinkLocal) {
				t.Fatalf("link-local body mismatch: %#v", got.LinkLocal)
			}
		case LSAFunctionIntraAreaPrefix:
			if !reflect.DeepEqual(got.Prefix, want.Prefix) {
				t.Fatalf("intra-area prefix body mismatch: %#v", got.Prefix)
			}
		default:
			if !reflect.DeepEqual(got.Unknown, want.Unknown) {
				t.Fatalf("unknown body mismatch: %#v", got.Unknown)
			}
		}
	}
}

func TestUnknownLSAPayloadIsCopied(t *testing.T) {
	raw := mustMarshalLSA(t, unknownLSATest(t))
	l, err := DecodeLSA(raw)
	if err != nil {
		t.Fatal(err)
	}
	raw[LSAHeaderLen] = 0x00
	if l.Unknown.Payload[0] != 0xde {
		t.Fatalf("unknown payload aliases the input buffer: %x", l.Unknown.Payload)
	}
}

func TestLSAHeaderFields(t *testing.T) {
	h := LSAHeader{
		Age:    MaxAge,
		Type:   LSATypeRouter,
		Length: LSAHeaderLen,
	}
	if h.AgeSeconds() != MaxAge || h.DoNotAge() {
		t.Fatal("unexpected age decoding")
	}
	if h.Type.FunctionCode() != LSAFunctionRouter {
		t.Fatal("unexpected function code")
	}
	if h.Type.Scope() != ScopeArea {
		t.Fatal("router LSA should use area scope")
	}
	h.Age = 0x8000 | 1
	if !h.DoNotAge() || h.AgeSeconds() != 1 {
		t.Fatal("DoNotAge bit was not decoded")
	}
}

func TestLSALengthMustBeExact(t *testing.T) {
	raw := mustMarshalLSA(t, routerLSATest(t))
	if _, err := DecodeLSA(raw[:len(raw)-1]); !errors.Is(err, ErrShortBuffer) {
		t.Fatalf("truncated LSA: got %v, want ErrShortBuffer", err)
	}
	extra := append(append([]byte(nil), raw...), 0)
	if _, err := DecodeLSA(extra); !errors.Is(err, ErrTrailingData) {
		t.Fatalf("trailing data: got %v, want ErrTrailingData", err)
	}
}
