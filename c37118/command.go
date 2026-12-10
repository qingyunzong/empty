package c37118

import (
	"encoding/binary"
	"errors"
	"fmt"
)

// Command codes for the CMD word of a command frame.
const (
	CmdDataOff     uint16 = 1 // turn off transmission of data frames
	CmdDataOn      uint16 = 2 // turn on transmission of data frames
	CmdSendHeader  uint16 = 3 // send header frame
	CmdSendConfig1 uint16 = 4 // send configuration frame 1
	CmdSendConfig2 uint16 = 5 // send configuration frame 2
	CmdSendConfig3 uint16 = 6 // send configuration frame 3
	CmdExtended    uint16 = 7 // extended frame: 2-byte length + user data follow
)

// CommandFrame is a decoded command frame. Ext carries the extended frame
// user data and is only valid when Command == CmdExtended.
type CommandFrame struct {
	Header
	Command uint16
	Ext     []byte
}

func (c *CommandFrame) Type() FrameType { return FrameCommand }

func decodeCommandFrame(h Header, body []byte) (*CommandFrame, error) {
	if len(body) < 2 {
		return nil, errors.New("c37118: command frame missing CMD word")
	}
	cf := &CommandFrame{Header: h, Command: binary.BigEndian.Uint16(body)}
	rest := body[2:]
	if cf.Command == CmdExtended {
		if len(rest) < 2 {
			return nil, errors.New("c37118: extended command missing length word")
		}
		n := int(binary.BigEndian.Uint16(rest))
		if len(rest)-2 != n {
			return nil, fmt.Errorf("%w: extended command declares %d byte(s), %d present",
				ErrChannelConflict, n, len(rest)-2)
		}
		cf.Ext = append([]byte(nil), rest[2:]...)
	} else if len(rest) != 0 {
		return nil, fmt.Errorf("%w: %d trailing byte(s) after command word",
			ErrChannelConflict, len(rest))
	}
	return cf, nil
}

func (c *CommandFrame) MarshalBinary() ([]byte, error) {
	body := appendU16(nil, c.Command)
	if c.Command == CmdExtended {
		if len(c.Ext) > 0xFFFF {
			return nil, ErrFrameTooLarge
		}
		body = appendU16(body, uint16(len(c.Ext)))
		body = append(body, c.Ext...)
	} else if len(c.Ext) != 0 {
		return nil, errors.New("c37118: extended data requires Command == CmdExtended")
	}
	return marshalFrame(FrameCommand, &c.Header, body)
}
