package amqp

// AMQP 1.0 descriptor codes (spec sections 2.7, 3.5, 5.2).
const (
	DescOpen        ULong = 0x10
	DescBegin       ULong = 0x11
	DescAttach      ULong = 0x12
	DescFlow        ULong = 0x13
	DescTransfer    ULong = 0x14
	DescDisposition ULong = 0x15
	DescDetach      ULong = 0x16
	DescEnd         ULong = 0x17
	DescClose       ULong = 0x18

	DescError ULong = 0x1d

	DescSource      ULong = 0x28
	DescTarget      ULong = 0x29
	DescCoordinator ULong = 0x30

	DescReceived ULong = 0x23
	DescAccepted ULong = 0x24
	DescRejected ULong = 0x25
	DescReleased ULong = 0x26
	DescModified ULong = 0x27

	DescHeader                ULong = 0x70
	DescDeliveryAnnotations   ULong = 0x71
	DescMessageAnnotations    ULong = 0x72
	DescProperties            ULong = 0x73
	DescApplicationProperties ULong = 0x74
	DescData                  ULong = 0x75
	DescAmqpSequence          ULong = 0x76
	DescAmqpValue             ULong = 0x77
	DescFooter                ULong = 0x78

	DescSASLMechanisms ULong = 0x40
	DescSASLInit       ULong = 0x41
	DescSASLChallenge  ULong = 0x42
	DescSASLResponse   ULong = 0x43
	DescSASLOutcome    ULong = 0x44
)

// compositeFactory builds an empty composite for the decoder registry.
type compositeFactory func() Unmarshaler

var registry = map[ULong]compositeFactory{
	DescOpen:        func() Unmarshaler { return &Open{} },
	DescBegin:       func() Unmarshaler { return &Begin{} },
	DescAttach:      func() Unmarshaler { return &Attach{} },
	DescFlow:        func() Unmarshaler { return &Flow{} },
	DescTransfer:    func() Unmarshaler { return &Transfer{} },
	DescDisposition: func() Unmarshaler { return &Disposition{} },
	DescDetach:      func() Unmarshaler { return &Detach{} },
	DescEnd:         func() Unmarshaler { return &End{} },
	DescClose:       func() Unmarshaler { return &Close{} },
	DescError:       func() Unmarshaler { return &Error{} },

	DescSource:      func() Unmarshaler { return &Source{} },
	DescTarget:      func() Unmarshaler { return &Target{} },
	DescCoordinator: func() Unmarshaler { return &Coordinator{} },

	DescReceived: func() Unmarshaler { return &Received{} },
	DescAccepted: func() Unmarshaler { return &Accepted{} },
	DescRejected: func() Unmarshaler { return &Rejected{} },
	DescReleased: func() Unmarshaler { return &Released{} },
	DescModified: func() Unmarshaler { return &Modified{} },

	DescHeader:                func() Unmarshaler { return &Header{} },
	DescDeliveryAnnotations:   func() Unmarshaler { return &DeliveryAnnotations{} },
	DescMessageAnnotations:    func() Unmarshaler { return &MessageAnnotations{} },
	DescProperties:            func() Unmarshaler { return &Properties{} },
	DescApplicationProperties: func() Unmarshaler { return &ApplicationProperties{} },
	DescData:                  func() Unmarshaler { return &Data{} },
	DescAmqpSequence:          func() Unmarshaler { return &AmqpSequence{} },
	DescAmqpValue:             func() Unmarshaler { return &AmqpValue{} },
	DescFooter:                func() Unmarshaler { return &Footer{} },

	DescSASLMechanisms: func() Unmarshaler { return &SASLMechanisms{} },
	DescSASLInit:       func() Unmarshaler { return &SASLInit{} },
	DescSASLChallenge:  func() Unmarshaler { return &SASLChallenge{} },
	DescSASLResponse:   func() Unmarshaler { return &SASLResponse{} },
	DescSASLOutcome:    func() Unmarshaler { return &SASLOutcome{} },
}
