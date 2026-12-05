package ipvs

import "time"

// Planner translates Services and EndpointSlices into the desired IPVS
// table for this node.
type Planner struct {
	NodeName string
	NodeIPs  []string // node addresses (dual-stack) used for NodePort VSes

	// MasqueradeCIDRs are source CIDRs (e.g. pod CIDRs) that must be
	// SNATed when traffic leaves the node; they form the masquerade set.
	MasqueradeCIDRs []string
}

// epTarget is a resolved backend candidate for one service port.
type epTarget struct {
	IP          string
	Port        int32
	NodeName    string
	Ready       bool
	Terminating bool
}

// BuildDesired computes the full desired IPVS table for the given
// Services and EndpointSlices as observed by this node.
func (p *Planner) BuildDesired(services []*Service, slices []*EndpointSlice) *Table {
	t := NewTable()
	for _, cidr := range p.MasqueradeCIDRs {
		t.MasqueradeCIDRs[cidr] = true
	}

	slicesBySvc := map[string][]*EndpointSlice{}
	for _, sl := range slices {
		slicesBySvc[sl.ServiceName] = append(slicesBySvc[sl.ServiceName], sl)
	}

	for _, svc := range services {
		svcSlices := slicesBySvc[svc.ID()]
		p.recordHealthCheck(t, svc, svcSlices)

		scheduler := svc.Scheduler
		if scheduler == "" {
			scheduler = SchedulerRR
		}
		var affinity time.Duration
		if svc.SessionAffinity.Type == AffinityClientIP {
			timeout := svc.SessionAffinity.TimeoutSeconds
			if timeout <= 0 {
				timeout = defaultClientIPTimeoutSeconds
			}
			affinity = time.Duration(timeout) * time.Second
		}

		for _, sp := range svc.Ports {
			all := endpointsFor(svcSlices, sp)
			external := all
			if svc.ExternalTrafficPolicy == TrafficPolicyLocal {
				external = filterLocal(all, p.NodeName)
			}
			// Cluster policy SNATs external traffic (client source is
			// not preserved); Local policy keeps the client source.
			masqExternal := svc.ExternalTrafficPolicy != TrafficPolicyLocal

			for _, ip := range svc.ClusterIPs {
				p.addVS(t, svc, sp, ip, sp.Port, scheduler, affinity, false, all, false)
			}
			if svc.Type == "NodePort" || svc.Type == "LoadBalancer" {
				if sp.NodePort != 0 {
					for _, nodeIP := range p.NodeIPs {
						p.addVS(t, svc, sp, nodeIP, sp.NodePort, scheduler, affinity, true, external, masqExternal)
					}
				}
			}
			for _, ip := range svc.ExternalIPs {
				p.addVS(t, svc, sp, ip, sp.Port, scheduler, affinity, true, external, masqExternal)
			}
			for _, ip := range svc.LoadBalancerIPs {
				p.addVS(t, svc, sp, ip, sp.Port, scheduler, affinity, true, external, masqExternal)
			}
		}
	}
	return t
}

// addVS registers one virtual server plus its real servers. Endpoints
// whose family does not match the VS address are skipped, giving exact
// dual-stack behavior.
func (p *Planner) addVS(t *Table, svc *Service, sp ServicePort, addr string, port int32,
	scheduler string, affinity time.Duration, external bool, targets []epTarget, masq bool) {

	fam := familyOf(addr)
	if fam == "" {
		return
	}
	key := VSKey{Address: addr, Port: port, Protocol: sp.Protocol}
	if _, ok := t.VirtualServers[key]; !ok {
		t.VirtualServers[key] = &VirtualServer{
			Key:             key,
			Scheduler:       scheduler,
			AffinityTimeout: affinity,
			ServiceID:       svc.ID(),
			PortName:        sp.Name,
			External:        external,
		}
	}
	for _, tgt := range targets {
		if familyOf(tgt.IP) != fam {
			continue
		}
		rk := RSKey{VS: key, Address: tgt.IP, Port: tgt.Port}
		if _, ok := t.RealServers[rk]; ok {
			continue
		}
		weight := int32(1)
		if tgt.Terminating || !tgt.Ready {
			weight = 0
		}
		t.RealServers[rk] = &RealServer{
			Key:         rk,
			Weight:      weight,
			Masquerade:  masq,
			Local:       tgt.NodeName == p.NodeName,
			Terminating: tgt.Terminating,
		}
	}
}

// recordHealthCheck publishes the number of healthy local endpoints for
// Local-policy services. A zero count means the node must not respond
// to LB health checks (blackhole).
func (p *Planner) recordHealthCheck(t *Table, svc *Service, svcSlices []*EndpointSlice) {
	if svc.ExternalTrafficPolicy != TrafficPolicyLocal || svc.HealthCheckNodePort == 0 {
		return
	}
	seen := map[string]bool{}
	count := 0
	for _, sl := range svcSlices {
		for _, ep := range sl.Endpoints {
			if ep.NodeName != p.NodeName || !ep.Ready || ep.Terminating {
				continue
			}
			for _, addr := range ep.Addresses {
				if !seen[addr] {
					seen[addr] = true
					count++
				}
			}
		}
	}
	t.HealthChecks[svc.HealthCheckNodePort] += count
}

// endpointsFor resolves the backends of one service port across all
// slices of the service. Ready endpoints get weight 1; terminating
// endpoints are kept with weight 0 so existing connections drain.
func endpointsFor(slices []*EndpointSlice, sp ServicePort) []epTarget {
	var out []epTarget
	for _, sl := range slices {
		port := sp.TargetPort
		for _, ep := range sl.Ports {
			if ep.Name == sp.Name && (ep.Protocol == "" || ep.Protocol == sp.Protocol) && ep.Port != 0 {
				port = ep.Port
			}
		}
		for _, e := range sl.Endpoints {
			if !e.Ready && !e.Terminating {
				continue // not-ready and not terminating: excluded entirely
			}
			for _, addr := range e.Addresses {
				out = append(out, epTarget{
					IP:          addr,
					Port:        port,
					NodeName:    e.NodeName,
					Ready:       e.Ready && !e.Terminating,
					Terminating: e.Terminating,
				})
			}
		}
	}
	return out
}

func filterLocal(targets []epTarget, nodeName string) []epTarget {
	var out []epTarget
	for _, tgt := range targets {
		if tgt.NodeName == nodeName {
			out = append(out, tgt)
		}
	}
	return out
}
