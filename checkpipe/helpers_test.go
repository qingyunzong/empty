package checkpipe_test

func deterministicPayload(id int, size int) []byte {
	payload := make([]byte, size)
	for index := range payload {
		payload[index] = byte(id*31 + index*7 + (id >> 8) + (index >> 3))
	}
	return payload
}
