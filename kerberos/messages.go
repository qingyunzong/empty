package kerberos

import (
	"fmt"
	"math"
	"time"
)

type Ticket struct {
	TktVNO  int64
	Realm   string
	SName   PrincipalName
	EncPart EncryptedData
}

func (t Ticket) Validate() error {
	if t.TktVNO != 5 {
		return fmt.Errorf("kerberos: Ticket: %w: tkt-vno=%d", ErrUnsupportedVersion, t.TktVNO)
	}
	if err := ValidateKerberosText(t.Realm); err != nil {
		return fmt.Errorf("kerberos: Ticket.realm: %w", err)
	}
	if err := t.SName.Validate(); err != nil {
		return fmt.Errorf("kerberos: Ticket.sname: %w", err)
	}
	if err := t.EncPart.Validate(); err != nil {
		return fmt.Errorf("kerberos: Ticket.enc-part: %w", err)
	}
	return nil
}

func (t Ticket) Encode() ([]byte, error) {
	if err := t.Validate(); err != nil {
		return nil, err
	}
	realmTLV := AppendGeneralString(nil, t.Realm)
	snameTLV, err := t.SName.Encode()
	if err != nil {
		return nil, err
	}
	encPartTLV, err := t.EncPart.Encode()
	if err != nil {
		return nil, err
	}

	content := AppendContext(nil, 0, AppendInteger(nil, t.TktVNO))
	content = AppendContext(content, 1, realmTLV)
	content = AppendContext(content, 2, snameTLV)
	content = AppendContext(content, 3, encPartTLV)
	sequenceTLV := AppendSequence(nil, content)
	return AppendApplication(nil, ApplicationTicket, sequenceTLV), nil
}

type Authenticator struct {
	AuthenticatorVNO     int64
	Realm                string
	CName                PrincipalName
	Checksum             Checksum
	HasChecksum          bool
	CUSec                int64
	CTime                time.Time
	SubKey               EncryptionKey
	HasSubKey            bool
	SequenceNumber       int64
	HasSequenceNumber    bool
	AuthorizationData    AuthorizationData
	HasAuthorizationData bool
}

func (a Authenticator) Validate() error {
	if a.AuthenticatorVNO != 5 {
		return fmt.Errorf("kerberos: Authenticator: %w: authenticator-vno=%d", ErrUnsupportedVersion, a.AuthenticatorVNO)
	}
	if err := ValidateKerberosText(a.Realm); err != nil {
		return fmt.Errorf("kerberos: Authenticator.crealm: %w", err)
	}
	if err := a.CName.Validate(); err != nil {
		return fmt.Errorf("kerberos: Authenticator.cname: %w", err)
	}
	if a.CUSec < 0 || a.CUSec > 999999 {
		return fmt.Errorf("kerberos: Authenticator.cusec: %w: %d", ErrInvalidTime, a.CUSec)
	}
	if a.CTime.IsZero() {
		return fmt.Errorf("kerberos: Authenticator.ctime: %w: missing time", ErrInvalidTime)
	}
	if a.HasChecksum {
		if err := a.Checksum.Validate(); err != nil {
			return fmt.Errorf("kerberos: Authenticator.cksum: %w", err)
		}
	}
	if a.HasSubKey {
		if err := a.SubKey.Validate(); err != nil {
			return fmt.Errorf("kerberos: Authenticator.subkey: %w", err)
		}
	}
	if a.HasSequenceNumber && (a.SequenceNumber < 0 || a.SequenceNumber > math.MaxUint32) {
		return fmt.Errorf("kerberos: Authenticator.seq-number: %w: %d", ErrIntegerOutOfRange, a.SequenceNumber)
	}
	for i, entry := range a.AuthorizationData {
		if err := entry.Validate(); err != nil {
			return fmt.Errorf("kerberos: Authenticator.authorization-data[%d]: %w", i, err)
		}
	}
	return nil
}

func (a Authenticator) Encode() ([]byte, error) {
	if err := a.Validate(); err != nil {
		return nil, err
	}
	realmTLV := AppendGeneralString(nil, a.Realm)
	cnameTLV, err := a.CName.Encode()
	if err != nil {
		return nil, err
	}

	content := AppendContext(nil, 0, AppendInteger(nil, a.AuthenticatorVNO))
	content = AppendContext(content, 1, realmTLV)
	content = AppendContext(content, 2, cnameTLV)
	if a.HasChecksum {
		checksumTLV, err := a.Checksum.Encode()
		if err != nil {
			return nil, err
		}
		content = AppendContext(content, 3, checksumTLV)
	}
	content = AppendContext(content, 4, AppendInteger(nil, a.CUSec))
	content = AppendContext(content, 5, AppendGeneralizedTime(nil, a.CTime))
	if a.HasSubKey {
		subKeyTLV, err := a.SubKey.Encode()
		if err != nil {
			return nil, err
		}
		content = AppendContext(content, 6, subKeyTLV)
	}
	if a.HasSequenceNumber {
		content = AppendContext(content, 7, AppendInteger(nil, a.SequenceNumber))
	}
	if a.HasAuthorizationData || len(a.AuthorizationData) > 0 {
		authorizationTLV, err := a.AuthorizationData.Encode()
		if err != nil {
			return nil, err
		}
		content = AppendContext(content, 8, authorizationTLV)
	}
	sequenceTLV := AppendSequence(nil, content)
	return AppendApplication(nil, ApplicationAuthenticator, sequenceTLV), nil
}

type APReq struct {
	PVNO          int64
	MsgType       int64
	Options       APOptions
	Ticket        Ticket
	Authenticator Authenticator
}

type APREQ = APReq

func (a APReq) Validate() error {
	if a.PVNO != 5 {
		return fmt.Errorf("kerberos: AP-REQ: %w: pvno=%d", ErrUnsupportedVersion, a.PVNO)
	}
	if a.MsgType != 14 {
		return fmt.Errorf("kerberos: AP-REQ: %w: msg-type=%d", ErrUnexpectedMessageType, a.MsgType)
	}
	if err := a.Ticket.Validate(); err != nil {
		return fmt.Errorf("kerberos: AP-REQ.ticket: %w", err)
	}
	if err := a.Authenticator.Validate(); err != nil {
		return fmt.Errorf("kerberos: AP-REQ.authenticator: %w", err)
	}
	return nil
}

func (a APReq) Encode() ([]byte, error) {
	if err := a.Validate(); err != nil {
		return nil, err
	}
	optionsTLV := AppendBitString(nil, a.Options.UnusedBits, a.Options.Data)
	ticketTLV, err := a.Ticket.Encode()
	if err != nil {
		return nil, err
	}
	authenticatorTLV, err := a.Authenticator.Encode()
	if err != nil {
		return nil, err
	}

	content := AppendContext(nil, 0, AppendInteger(nil, a.PVNO))
	content = AppendContext(content, 1, AppendInteger(nil, a.MsgType))
	content = AppendContext(content, 2, optionsTLV)
	content = AppendContext(content, 3, ticketTLV)
	content = AppendContext(content, 4, authenticatorTLV)
	sequenceTLV := AppendSequence(nil, content)
	return AppendApplication(nil, ApplicationAPREQ, sequenceTLV), nil
}

func ParseAPREQ(data []byte) (APREQ, error) { return ParseAPReq(data) }

func DecodeAPReq(data []byte) (APReq, error) { return ParseAPReq(data) }

func DecodeAPREQ(data []byte) (APREQ, error) { return ParseAPREQ(data) }

func EncodeAPReq(message APReq) ([]byte, error) { return message.Encode() }

func EncodeAPREQ(message APREQ) ([]byte, error) { return message.Encode() }

func EncodeTicket(ticket Ticket) ([]byte, error) { return ticket.Encode() }

func EncodeAuthenticator(authenticator Authenticator) ([]byte, error) {
	return authenticator.Encode()
}

type MessageKind int

const (
	MessageUnknown MessageKind = iota
	MessageTicket
	MessageAuthenticator
	MessageAPReq
)

type Message struct {
	Kind          MessageKind
	Ticket        *Ticket
	Authenticator *Authenticator
	APReq         *APReq
}

func ParseMessage(data []byte) (*Message, error) {
	outer, err := ReadOneTLV(data)
	if err != nil {
		return nil, err
	}
	if outer.Class != ClassApplication || !outer.Constructed {
		return nil, decodeError(outer.Offset, "KerberosMessage", fmt.Errorf("%w: expected application constructed tag", ErrUnexpectedTag))
	}

	switch outer.Tag {
	case ApplicationTicket:
		ticket, err := ParseTicket(data)
		if err != nil {
			return nil, err
		}
		return &Message{Kind: MessageTicket, Ticket: &ticket}, nil
	case ApplicationAuthenticator:
		authenticator, err := ParseAuthenticator(data)
		if err != nil {
			return nil, err
		}
		return &Message{Kind: MessageAuthenticator, Authenticator: &authenticator}, nil
	case ApplicationAPREQ:
		apReq, err := ParseAPReq(data)
		if err != nil {
			return nil, err
		}
		return &Message{Kind: MessageAPReq, APReq: &apReq}, nil
	default:
		return nil, decodeError(outer.Offset, "KerberosMessage", fmt.Errorf("%w: unsupported application tag %d", ErrUnexpectedTag, outer.Tag))
	}
}
