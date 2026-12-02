package simnet

import "testing"

// One dead gateway must never push a neighbour past LocksPerGW*1.5 links,
// and a room's backup is never its primary.
func TestBLEBackupSpread(t *testing.T) {
	for _, l := range []Layout{
		{Building: 1, Floors: 4, Rooms: 40, LocksPerGW: 20},
		{Building: 1, Floors: 6, Rooms: 30, LocksPerGW: 15},
		{Building: 1, Floors: 3, Rooms: 20, LocksPerGW: 20},
		{Building: 1, Floors: 5, Rooms: 60, LocksPerGW: 20},
	} {
		n := l.Floors * l.BLEGatewaysPerFloor()
		for dead := 1; dead <= n; dead++ {
			load := make([]int, n+1)
			for f := 1; f <= l.Floors; f++ {
				for r := 1; r <= l.Rooms; r++ {
					p, b := l.BLEPrimary(f, r), l.BLEBackup(f, r)
					if b == p || b < 1 || b > n {
						t.Fatalf("%+v room %d%02d: primary %d backup %d", l, f, r, p, b)
					}
					if p == dead {
						load[b]++
					} else {
						load[p]++
					}
				}
			}
			max := l.LocksPerGW + (l.LocksPerGW+1)/2
			for g, c := range load {
				if g != dead && c > max {
					t.Errorf("%+v gateway %d dead: gateway %d carries %d > %d", l, dead, g, c, max)
				}
			}
		}
	}
}
