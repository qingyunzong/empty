package checkpipe

import (
	"context"
	"fmt"
	"hash/crc64"
	"runtime"
	"sync"
	"time"
)

type ChecksumFunc func(payload []byte) uint64

type Request struct {
	BatchID     uint64
	Seq         uint64
	Payload     []byte
	LoadPayload func() ([]byte, error)
}

type Result struct {
	BatchID  uint64
	Seq      uint64
	Checksum uint64
	Elapsed  time.Duration
	Err      error
}

type Future struct {
	done   chan struct{}
	result Result
}

func (f *Future) Done() <-chan struct{} {
	return f.done
}

func (f *Future) Wait(ctx context.Context) (Result, error) {
	if ctx == nil {
		ctx = context.Background()
	}
	select {
	case <-f.done:
		return f.result, nil
	case <-ctx.Done():
		return Result{}, ctx.Err()
	}
}

func (f *Future) Get() (Result, bool) {
	select {
	case <-f.done:
		return f.result, true
	default:
		return Result{}, false
	}
}

func (f *Future) complete(result Result) {
	f.result = result
	close(f.done)
}

type Config struct {
	Capacity      int
	Workers       int
	Hasher        ChecksumFunc
	ResultHandler func(Result)
}

type Pipeline struct {
	channel   *Channel[pipelineJob]
	hasher    ChecksumFunc
	handler   func(Result)
	workers   int
	wg        sync.WaitGroup
	closeOnce sync.Once
}

type pipelineJob struct {
	request Request
	future  *Future
}

var crc64ISO = crc64.MakeTable(crc64.ISO)

func DefaultChecksum(payload []byte) uint64 {
	return crc64.Checksum(payload, crc64ISO)
}

func New(cfg Config) *Pipeline {
	if cfg.Capacity <= 0 {
		cfg.Capacity = 4096
	}
	if cfg.Workers <= 0 {
		cfg.Workers = runtime.GOMAXPROCS(0)
		if cfg.Workers < 1 {
			cfg.Workers = 1
		}
	}
	if cfg.Hasher == nil {
		cfg.Hasher = DefaultChecksum
	}

	pipeline := &Pipeline{
		channel: NewChannel[pipelineJob](cfg.Capacity),
		hasher:  cfg.Hasher,
		handler: cfg.ResultHandler,
		workers: cfg.Workers,
	}
	pipeline.wg.Add(cfg.Workers)
	for index := 0; index < cfg.Workers; index++ {
		go pipeline.worker()
	}
	return pipeline
}

func (p *Pipeline) Len() int {
	return p.channel.Len()
}

func (p *Pipeline) Submit(ctx context.Context, request Request) (*Future, error) {
	future := &Future{done: make(chan struct{})}
	job := pipelineJob{request: request, future: future}
	if err := p.channel.Send(ctx, job); err != nil {
		return nil, err
	}
	return future, nil
}

func (p *Pipeline) Close(ctx context.Context) error {
	if ctx == nil {
		ctx = context.Background()
	}

	p.closeOnce.Do(func() {
		_ = p.channel.Close()
	})

	done := make(chan struct{})
	go func() {
		p.wg.Wait()
		close(done)
	}()

	select {
	case <-done:
		return nil
	case <-ctx.Done():
		return ctx.Err()
	}
}

func (p *Pipeline) worker() {
	defer p.wg.Done()

	for {
		job, err := p.channel.Recv(context.Background())
		if err != nil {
			return
		}
		p.process(job)
	}
}

func (p *Pipeline) process(job pipelineJob) {
	result := Result{
		BatchID: job.request.BatchID,
		Seq:     job.request.Seq,
	}

	payload := job.request.Payload
	if payload == nil && job.request.LoadPayload != nil {
		loaded, err := job.request.LoadPayload()
		if err != nil {
			result.Err = fmt.Errorf("checkpipe: load payload: %w", err)
		} else {
			payload = loaded
		}
	}

	if result.Err == nil {
		func() {
			defer func() {
				if recovered := recover(); recovered != nil {
					result.Err = fmt.Errorf("checkpipe: checker panic: %v", recovered)
				}
			}()
			start := time.Now()
			result.Checksum = p.hasher(payload)
			result.Elapsed = time.Since(start)
		}()
	}

	if p.handler != nil {
		func() {
			defer func() {
				if recovered := recover(); recovered != nil {
					result.Err = fmt.Errorf("checkpipe: result handler panic: %v", recovered)
				}
			}()
			p.handler(result)
		}()
	}

	job.future.complete(result)
}
