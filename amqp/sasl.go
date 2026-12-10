package amqp

import "time"

func timeIsZero(t Timestamp) bool {
	return time.Time(t).IsZero() || time.Time(t).UnixMilli() == 0
}

// SASLMechanisms server frame (spec 5.3.3.1).
type SASLMechanisms struct {
	SaslServerMechanisms []Symbol
}

// NewSASLMechanisms advertises the supported SASL mechanism symbols.
func NewSASLMechanisms(mechanisms ...Symbol) *SASLMechanisms {
	return &SASLMechanisms{SaslServerMechanisms: mechanisms}
}

func (s *SASLMechanisms) Descriptor() ULong { return DescSASLMechanisms }

func (s *SASLMechanisms) Fields() ([]any, error) {
	return []any{symbolsOrNil(s.SaslServerMechanisms)}, nil
}

func (s *SASLMechanisms) UnmarshalAMQP(list List) error {
	var err error
	s.SaslServerMechanisms, err = fSymbolArray(list, 0, "sasl-mechanisms.sasl-server-mechanisms")
	return err
}

// SASLInit client frame (spec 5.3.3.2).
type SASLInit struct {
	Mechanism       Symbol
	InitialResponse Binary
	Hostname        string
}

// NewSASLInit begins SASL negotiation with the chosen mechanism.
func NewSASLInit(mechanism Symbol) *SASLInit {
	return &SASLInit{Mechanism: mechanism}
}

func (s *SASLInit) Descriptor() ULong { return DescSASLInit }

func (s *SASLInit) Fields() ([]any, error) {
	return trimFields([]any{
		s.Mechanism,
		nilIfEmptyBinary(s.InitialResponse),
		nilIfEmpty(s.Hostname),
	}), nil
}

func (s *SASLInit) UnmarshalAMQP(list List) error {
	var err error
	if s.Mechanism, err = fSymbol(list, 0, "sasl-init.mechanism"); err != nil {
		return err
	}
	if s.InitialResponse, err = fBinary(list, 1, "sasl-init.initial-response"); err != nil {
		return err
	}
	s.Hostname, err = fString(list, 2, "sasl-init.hostname")
	return err
}

// SASLChallenge server frame (spec 5.3.3.3).
type SASLChallenge struct{ Challenge Binary }

// NewSASLChallenge wraps a server challenge blob.
func NewSASLChallenge(challenge []byte) *SASLChallenge {
	return &SASLChallenge{Challenge: Binary(challenge)}
}

func (s *SASLChallenge) Descriptor() ULong { return DescSASLChallenge }
func (s *SASLChallenge) Fields() ([]any, error) {
	return []any{s.Challenge}, nil
}
func (s *SASLChallenge) UnmarshalAMQP(list List) error {
	var err error
	s.Challenge, err = fBinary(list, 0, "sasl-challenge.challenge")
	return err
}

// SASLResponse client frame (spec 5.3.3.4).
type SASLResponse struct{ Response Binary }

// NewSASLResponse wraps a client response blob.
func NewSASLResponse(response []byte) *SASLResponse {
	return &SASLResponse{Response: Binary(response)}
}

func (s *SASLResponse) Descriptor() ULong { return DescSASLResponse }
func (s *SASLResponse) Fields() ([]any, error) {
	return []any{s.Response}, nil
}
func (s *SASLResponse) UnmarshalAMQP(list List) error {
	var err error
	s.Response, err = fBinary(list, 0, "sasl-response.response")
	return err
}

// SASL outcome codes (spec 5.3.3.5).
const (
	SASLOk      UByte = 0
	SASLAuth    UByte = 1
	SASLSys     UByte = 2
	SASLSysPerm UByte = 3
	SASLSysTemp UByte = 4
)

// SASLOutcome server frame (spec 5.3.3.5).
type SASLOutcome struct {
	Code  UByte
	Error *Error
}

// NewSASLOutcome terminates SASL negotiation with the given code.
func NewSASLOutcome(code UByte) *SASLOutcome {
	return &SASLOutcome{Code: code}
}

func (s *SASLOutcome) Descriptor() ULong { return DescSASLOutcome }

func (s *SASLOutcome) Fields() ([]any, error) {
	return trimFields([]any{s.Code, s.Error}), nil
}

func (s *SASLOutcome) UnmarshalAMQP(list List) error {
	var err error
	if s.Code, err = fUByte(list, 0, "sasl-outcome.code"); err != nil {
		return err
	}
	s.Error, err = fComposite(list, 1, "sasl-outcome.error", func() *Error { return &Error{} })
	return err
}
