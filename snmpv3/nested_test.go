package snmpv3

// buildNestedSequences constructs a contiguous chain of depth nested SEQUENCE
// TLVs without recursive copying. Every parent contains exactly one child.
func buildNestedSequences(depth int) []byte {
	if depth < 0 {
		return nil
	}

	sizes := make([]int, depth+1)
	headerSizes := make([]int, depth+1)
	sizes[0] = 2 // Innermost empty SEQUENCE: 30 00.
	headerSizes[0] = 2

	for layer := 1; layer <= depth; layer++ {
		childSize := sizes[layer-1]
		lengthEncodingSize := 1
		if childSize >= 0x80 {
			lengthOctets := 0
			for value := childSize; value > 0; value >>= 8 {
				lengthOctets++
			}
			lengthEncodingSize = 1 + lengthOctets // 0x8n prefix plus value octets
		}
		headerSize := 1 + lengthEncodingSize // tag plus length encoding
		headerSizes[layer] = headerSize
		sizes[layer] = headerSize + childSize
	}

	buffer := make([]byte, sizes[depth])
	starts := make([]int, depth+1)
	starts[depth] = 0
	for layer := depth; layer >= 1; layer-- {
		starts[layer-1] = starts[layer] + headerSizes[layer]
	}

	buffer[starts[0]] = tagSequence
	buffer[starts[0]+1] = 0
	for layer := 1; layer <= depth; layer++ {
		start := starts[layer]
		buffer[start] = tagSequence
		lengthEncoding := appendLength(nil, sizes[layer-1])
		copy(buffer[start+1:], lengthEncoding)
	}
	return buffer
}
