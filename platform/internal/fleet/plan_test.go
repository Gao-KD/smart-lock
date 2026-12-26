package fleet

import (
	"errors"
	"os"
	"strings"
	"testing"
)

func one(campus, name string, rooms ...string) Building {
	return Building{Campus: campus, Name: name, Floors: []Floor{{2, rooms}}}
}

func TestBuildingList(t *testing.T) {
	w := newWorld(t)
	w.importN(2, 4)

	// Before there is a list, whatever the installer types counts.
	if _, err := w.f.InstallLock(eu(lockEUI(1)), "1号楼", 3, "201", false); err != nil {
		t.Fatal(err)
	}
	if b := w.f.Buildings(); len(b) != 1 || b[0].Listed || b[0].ID != "1号楼" || b[0].Floors[0].Rooms[0] != "201" {
		t.Fatalf("%+v", b)
	}

	// The same name on two campuses is two buildings.
	west, err := w.f.AddBuilding(one("西校区", "1号楼", "201", "202"))
	if err != nil || west.ID != "西校区 1号楼" {
		t.Fatal(west, err)
	}
	if _, err := w.f.AddBuilding(one("西校区", "1号楼", "201")); !errors.Is(err, ErrPlanConflict) {
		t.Fatal(err)
	}
	for _, id := range []string{"1号楼", west.ID} { // 201 is free on the west campus
		room := map[string]string{"1号楼": "299", west.ID: "201"}[id]
		n := map[string]int{"1号楼": 2, west.ID: 3}[id]
		if _, err := w.f.InstallLock(eu(lockEUI(n)), id, 2, room, false); err != nil {
			t.Fatal(id, err)
		}
	}

	// Typing mistakes are refused, for every kind of device.
	free := eu(lockEUI(4))
	for _, c := range []struct {
		building, room string
		floor          int
	}{{"西校区1号楼", "202", 2}, {west.ID, "302", 2}, {west.ID, "202", 3}} {
		if _, err := w.f.InstallLock(free, c.building, c.floor, c.room, false); err == nil {
			t.Fatal("installed", c)
		}
		if _, err := w.f.InstallPhone(free, c.building, c.floor, c.room); err == nil {
			t.Fatal("installed", c)
		}
	}
	if _, err := w.f.InstallGateway(eu(gwEUI(1)), "2号楼", 1, 1, ""); err == nil {
		t.Fatal("gateway in an unknown building")
	}
	if _, err := w.f.InstallGateway(eu(gwEUI(1)), west.ID, 1, 1, ""); err != nil {
		t.Fatal(err) // no rooms on that floor, still a corridor
	}

	// Completing the old building keeps its ID and corrects the floor.
	old := one("东校区", "1号楼", "201", "202")
	old.ID = "1号楼"
	if _, err := w.f.SetBuilding(old); !errors.Is(err, ErrPlanConflict) || !strings.Contains(err.Error(), "299") {
		t.Fatal(err)
	}
	old.Floors[0].Rooms = append(old.Floors[0].Rooms, "299")
	if _, err := w.f.SetBuilding(old); err != nil {
		t.Fatal(err)
	}
	if d, _, _ := w.f.Device(eu(lockEUI(1))); d.Floor != 2 || d.Building != "1号楼" {
		t.Fatalf("%+v", d)
	}
	old.Campus = "西校区"
	if _, err := w.f.SetBuilding(old); !errors.Is(err, ErrPlanConflict) {
		t.Fatal("two buildings with one name", err)
	}

	if err := w.f.DeleteBuilding(west.ID); !errors.Is(err, ErrPlanConflict) {
		t.Fatal(err)
	}
	if _, err := w.f.AddBuilding(one("", "临时", "1")); err != nil {
		t.Fatal(err)
	}
	if err := w.f.DeleteBuilding("临时"); err != nil {
		t.Fatal(err)
	}
	w.open() // restart
	if b := w.f.Buildings(); len(b) != 2 || !b[0].Listed || !b[1].Listed || b[1].Campus != "东校区" {
		t.Fatalf("%+v", b)
	}
}

func TestBuildingListRejects(t *testing.T) {
	w := newWorld(t)
	for name, b := range map[string]Building{
		"no name":     one("", "", "1"),
		"slash":       one("", "a/b", "1"),
		"comma":       one("a,b", "c", "1"),
		"space":       one("", " a", "1"),
		"no rooms":    {Name: "a"},
		"empty floor": one("", "a"),
		"room twice":  {Name: "a", Floors: []Floor{{1, []string{"1"}}, {2, []string{"1"}}}},
		"floor twice": {Name: "a", Floors: []Floor{{1, []string{"1"}}, {1, []string{"2"}}}},
		"floor 0":     {Name: "a", Floors: []Floor{{0, []string{"1"}}}},
	} {
		if _, err := w.f.AddBuilding(b); !errors.Is(err, ErrPlanInvalid) {
			t.Errorf("%s: %v", name, err)
		}
	}
	if _, err := w.f.SetBuilding(Building{ID: "x", Name: "x"}); !errors.Is(err, ErrPlanUnknown) {
		t.Error(err)
	}
	// Nothing stays in memory that could not be stored.
	if err := os.Mkdir(w.path+".tmp", 0o700); err != nil {
		t.Fatal(err)
	}
	if _, err := w.f.AddBuilding(one("", "a", "1")); err == nil || len(w.f.Buildings()) != 0 {
		t.Error("kept", err)
	}
}
