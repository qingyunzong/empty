package merkleclock_test

import (
	"context"
	"fmt"
	"time"

	"prescreen.local/ps-21b862bd9c/merkleclock"
)

// Example_edgeSync 演示两个边缘节点经内存 Mesh 完成头交换与缺失子图补拉。
// 生产环境只需把 merkleclock.Transport 替换为基于真实网络的实现。
func Example_edgeSync() {
	mesh := merkleclock.NewMesh()
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	delivered := make(chan merkleclock.CID, 4)
	newNode := func(id string) *merkleclock.Coordinator {
		coord := merkleclock.NewCoordinator(merkleclock.CoordinatorConfig{
			Store:            merkleclock.NewStore(merkleclock.StoreConfig{}),
			Transport:        mesh.Transport(merkleclock.PeerID(id)),
			AnnounceInterval: 50 * time.Millisecond,
			WantTimeout:      200 * time.Millisecond,
			Deliver: func(ev *merkleclock.Event) {
				select {
				case delivered <- ev.CID:
				default:
				}
			},
		})
		coord.Start(ctx)
		return coord
	}

	alpha := newNode("alpha")
	beta := newNode("beta")
	defer alpha.Stop()
	defer beta.Stop()

	ev, err := alpha.AddLocal([]byte("hello-edge"))
	if err != nil {
		panic(err)
	}

	deadline := time.After(2 * time.Second)
	for {
		select {
		case cid := <-delivered:
			if cid == ev.CID && beta.Store().Has(ev.CID) {
				fmt.Println("beta replicated event from alpha")
				return
			}
		case <-deadline:
			fmt.Println("convergence timeout")
			return
		}
	}

	// Output: beta replicated event from alpha
}
