package cyphal

// CRC-16/CCITT-FALSE parameters used by the Cyphal/CAN transfer layer.
const (
	crc16Initial = uint16(0xFFFF)
	crc16Poly    = uint16(0x1021)
)

var crc16Table = func() [256]uint16 {
	var table [256]uint16
	for i := range table {
		crc := uint16(i) << 8
		for bit := 0; bit < 8; bit++ {
			if crc&0x8000 != 0 {
				crc = (crc << 1) ^ crc16Poly
			} else {
				crc <<= 1
			}
		}
		table[i] = crc
	}
	return table
}()

// CRC16CCITTFalse returns the CRC-16/CCITT-FALSE checksum of data.
func CRC16CCITTFalse(data []byte) uint16 {
	return CRC16CCITTFalseUpdate(crc16Initial, data)
}

// CRC16CCITTFalseUpdate continues a CRC-16/CCITT-FALSE computation. Pass
// crc16Initial (0xFFFF) when starting a new checksum.
func CRC16CCITTFalseUpdate(crc uint16, data []byte) uint16 {
	for _, b := range data {
		crc = (crc << 8) ^ crc16Table[byte(crc>>8)^b]
	}
	return crc
}
