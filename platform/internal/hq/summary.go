package hq

import (
	"strings"

	"github.com/Gao-KD/smart-lock/platform/internal/hqwire"
)

// summary is what the first page needs of a school, worked out once per
// changed state.
type summary struct {
	Locks       int            `json:"locks"`
	Rooms       int            `json:"rooms"`
	Offline     int            `json:"offline"`
	Low         int            `json:"low"`
	Waiting     int            `json:"waiting"`
	Gateways    int            `json:"gateways"`
	GatewaysOff int            `json:"gateways_off"`
	FW          map[string]int `json:"fw,omitempty"` // firmware of the locks, "" = not reported yet
	Buildings   []building     `json:"buildings"`
}

type building struct {
	ID          string `json:"building"`
	Campus      string `json:"campus,omitempty"`
	Name        string `json:"name"`
	Locks       int    `json:"locks"`
	Offline     int    `json:"offline"`
	Low         int    `json:"low"`
	Waiting     int    `json:"waiting"`
	Gateways    int    `json:"gateways"`
	GatewaysOff int    `json:"gateways_off"`
	// One string per floor from the lowest, one letter per room: o ok,
	// x offline, l low battery, w waiting, p phone only, n no lock.
	Floors []string `json:"floors"`
}

var letters = map[string]byte{hqwire.OK: 'o', hqwire.Off: 'x', hqwire.Low: 'l', hqwire.Wait: 'w', hqwire.Phone: 'p'}

func summarise(st *hqwire.State) summary {
	s := summary{FW: map[string]int{}, Buildings: make([]building, 0, len(st.Buildings))}
	doors := map[[2]string]*hqwire.Lock{}
	at := map[string]*building{}
	for _, b := range st.Buildings {
		s.Buildings = append(s.Buildings, building{ID: b.ID, Campus: b.Campus, Name: b.Name, Floors: []string{}})
	}
	for i := range s.Buildings {
		at[s.Buildings[i].ID] = &s.Buildings[i]
	}
	for i := range st.Locks {
		l := &st.Locks[i]
		b := at[l.Building]
		if b == nil {
			b = &building{} // counted for the school only
		}
		doors[[2]string{l.Building, l.Room}] = l
		s.Locks++
		b.Locks++
		s.FW[l.FW]++
		if l.Is == hqwire.Off {
			s.Offline++
			b.Offline++
		}
		if l.Low {
			s.Low++
			b.Low++
		}
		if l.Is == hqwire.Wait {
			s.Waiting++
			b.Waiting++
		}
	}
	for _, g := range st.Gateways {
		b := at[g.Building]
		if b == nil {
			b = &building{}
		}
		s.Gateways++
		b.Gateways++
		if !g.Online {
			s.GatewaysOff++
			b.GatewaysOff++
		}
	}
	for i, b := range st.Buildings {
		for _, f := range b.Floors {
			var line strings.Builder
			for _, room := range f.Rooms {
				c := byte('n')
				if l := doors[[2]string{b.ID, room}]; l != nil && letters[l.Is] != 0 {
					c = letters[l.Is]
				}
				line.WriteByte(c)
			}
			s.Rooms += len(f.Rooms)
			s.Buildings[i].Floors = append(s.Buildings[i].Floors, line.String())
		}
	}
	return s
}
