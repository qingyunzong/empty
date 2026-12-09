package pcep_test

import (
	"testing"

	pcep "prescreen.local/ps-d9249f2dc1"
)

func TestModuleRootAlias(t *testing.T) {
	data, err := pcep.ValidPathRequestFixture(77)
	if err != nil {
		t.Fatal(err)
	}
	message, err := pcep.ParsePathMessage(data)
	if err != nil {
		t.Fatal(err)
	}
	if message.RPRequestID != 77 || message.ObjectCount != 4 {
		t.Fatalf("root alias decoded message: rp=%d objects=%d", message.RPRequestID, message.ObjectCount)
	}
	if pcep.MessagePCReq != 3 || pcep.ClassRP != 2 || pcep.ClassLSPA != 9 || pcep.ClassERO != 7 {
		t.Fatal("root alias constants are incorrect")
	}
}
