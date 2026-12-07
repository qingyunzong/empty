package mcsfed

import (
	"fmt"
	"sort"
)

// fuseEndpoints merges all ready endpoints from the ranked declarations into
// a deterministic endpoint slice, an integer-weight-conserving topology view,
// Headless DNS records and (for Headless services) (clusterID, hostname)
// collision reports.
func fuseEndpoints(key Key, entries []rankedExport, serviceType ServiceType, cfg aggregateConfig) ([]Endpoint, *TopologyView, []DNSRecord, []HostnameCollision) {
	endpoints := make([]Endpoint, 0)
	for _, entry := range entries {
		for _, ep := range entry.export.Endpoints {
			if !ep.Ready {
				continue
			}
			if ep.ClusterID == "" {
				ep.ClusterID = entry.export.ClusterID
			}
			if ep.Weight <= 0 {
				ep.Weight = cfg.defaultEndpointWeight
			}
			endpoints = append(endpoints, ep)
		}
	}

	sort.SliceStable(endpoints, func(i, j int) bool {
		if endpoints[i].ClusterID != endpoints[j].ClusterID {
			return endpoints[i].ClusterID < endpoints[j].ClusterID
		}
		if endpoints[i].Hostname != endpoints[j].Hostname {
			return endpoints[i].Hostname < endpoints[j].Hostname
		}
		if endpoints[i].IP != endpoints[j].IP {
			return endpoints[i].IP < endpoints[j].IP
		}
		return endpoints[i].Weight < endpoints[j].Weight
	})

	dnsRecords := make([]DNSRecord, 0, len(endpoints))
	if serviceType == ServiceTypeHeadless {
		for _, ep := range endpoints {
			dnsRecords = append(dnsRecords, DNSRecord{
				Hostname:  ep.Hostname,
				ClusterID: ep.ClusterID,
				Namespace: key.Namespace,
				Service:   key.Name,
				FQDN:      DNSName(ep.Hostname, ep.ClusterID, key),
				IP:        ep.IP,
				Weight:    ep.Weight,
			})
		}
		sort.SliceStable(dnsRecords, func(i, j int) bool {
			if dnsRecords[i].FQDN != dnsRecords[j].FQDN {
				return dnsRecords[i].FQDN < dnsRecords[j].FQDN
			}
			return dnsRecords[i].IP < dnsRecords[j].IP
		})
	}

	collisions := detectHostnameCollisions(key, endpoints)
	topology := buildTopology(key, endpoints, serviceType)
	return endpoints, topology, dnsRecords, collisions
}

// detectHostnameCollisions groups ready endpoints by (clusterID, hostname) and
// reports groups with more than one record. The FQDN embeds both components,
// so such a group is exactly a <hostname>.<clusterid>... record collision.
func detectHostnameCollisions(key Key, endpoints []Endpoint) []HostnameCollision {
	groups := make(map[string][]Endpoint)
	order := make([]string, 0)
	for _, ep := range endpoints {
		groupKey := ep.ClusterID + "\x00" + ep.Hostname
		if _, ok := groups[groupKey]; !ok {
			order = append(order, groupKey)
		}
		groups[groupKey] = append(groups[groupKey], ep)
	}

	collisions := make([]HostnameCollision, 0)
	for _, groupKey := range order {
		group := groups[groupKey]
		if len(group) <= 1 {
			continue
		}
		clusterID := group[0].ClusterID
		hostname := group[0].Hostname
		records := make([]CollisionRecord, 0, len(group))
		for _, ep := range group {
			records = append(records, CollisionRecord{IP: ep.IP, Weight: ep.Weight})
		}
		sort.SliceStable(records, func(i, j int) bool {
			if records[i].IP != records[j].IP {
				return records[i].IP < records[j].IP
			}
			return records[i].Weight < records[j].Weight
		})
		collision := HostnameCollision{
			ClusterID: clusterID,
			Hostname:  hostname,
			DNSName:   DNSName(hostname, clusterID, key),
			Records:   records,
		}
		collision.Fingerprint = fmt.Sprintf("%s|%s|%s", key.String(), collision.DNSName,
			collisionRecordFingerprint(records))
		collisions = append(collisions, collision)
	}
	sort.SliceStable(collisions, func(i, j int) bool {
		return collisions[i].Fingerprint < collisions[j].Fingerprint
	})
	return collisions
}

func collisionRecordFingerprint(records []CollisionRecord) string {
	out := ""
	for i, record := range records {
		if i > 0 {
			out += ";"
		}
		out += record.IP + "#" + fmt.Sprintf("%d", record.Weight)
	}
	return out
}

// buildTopology groups the sorted endpoints by cluster and sums integer
// weights. No normalization or float arithmetic happens, so the view
// conserves total weight exactly (verified by TopologyView.CheckConservation).
func buildTopology(key Key, endpoints []Endpoint, serviceType ServiceType) *TopologyView {
	view := &TopologyView{
		Namespace: key.Namespace,
		Name:      key.Name,
		Clusters:  []ClusterTopology{},
	}

	clusterIndex := make(map[string]int)
	for _, ep := range endpoints {
		idx, ok := clusterIndex[ep.ClusterID]
		if !ok {
			idx = len(view.Clusters)
			clusterIndex[ep.ClusterID] = idx
			view.Clusters = append(view.Clusters, ClusterTopology{
				ClusterID: ep.ClusterID,
				Endpoints: []WeightedEndpoint{},
			})
		}
		we := WeightedEndpoint{
			ClusterID: ep.ClusterID,
			Hostname:  ep.Hostname,
			IP:        ep.IP,
			Weight:    ep.Weight,
			Zone:      ep.Zone,
			NodeName:  ep.NodeName,
		}
		if serviceType == ServiceTypeHeadless {
			we.DNSName = DNSName(ep.Hostname, ep.ClusterID, key)
		}
		view.Clusters[idx].Endpoints = append(view.Clusters[idx].Endpoints, we)
		view.Clusters[idx].EndpointCount++
		view.Clusters[idx].Weight += ep.Weight
		view.TotalEndpoints++
		view.TotalWeight += ep.Weight
	}

	sort.SliceStable(view.Clusters, func(i, j int) bool {
		return view.Clusters[i].ClusterID < view.Clusters[j].ClusterID
	})
	return view
}
