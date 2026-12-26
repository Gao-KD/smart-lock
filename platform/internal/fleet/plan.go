package fleet

import (
	"errors"
	"fmt"
	"slices"
	"strings"
	"unicode"
	"unicode/utf8"
)

// The building list of one school: campuses, buildings, floors and rooms,
// entered before the devices are installed. A device keeps pointing at its
// building by ID, the text every interface uses as "building". The ID never
// changes, so a building can move to a campus or get another name without
// touching devices, events or an integrating system.
//
// A registry from before the list has none. Its buildings are the ones the
// installers typed; they show up as not Listed until somebody completes them.

type Floor struct {
	Floor int      `json:"floor"`
	Rooms []string `json:"rooms"`
}

type Building struct {
	ID     string  `json:"building"`
	Campus string  `json:"campus,omitempty"`
	Name   string  `json:"name"`
	Floors []Floor `json:"floors"`
	Listed bool    `json:"listed"` // on the list, not only known from devices
}

var (
	ErrPlanInvalid  = errors.New("invalid building")
	ErrPlanUnknown  = errors.New("no such building")
	ErrPlanConflict = errors.New("building conflict")
)

const maxRooms = 1000 // of one building

func planText(s string, max int) bool {
	return s != "" && s == strings.TrimSpace(s) && utf8.ValidString(s) && utf8.RuneCountInString(s) <= max &&
		!strings.ContainsFunc(s, func(r rune) bool { return unicode.IsControl(r) || strings.ContainsRune(`,"/`, r) })
}

// check validates b and returns the floor of every room.
func (b *Building) check() (map[string]int, error) {
	bad := func(format string, a ...any) (map[string]int, error) {
		return nil, fmt.Errorf("%w: %s", ErrPlanInvalid, fmt.Sprintf(format, a...))
	}
	if !planText(b.Name, 24) || b.Campus != "" && !planText(b.Campus, 24) {
		return bad("name (and campus) need 1 to 24 characters without , / or quotes")
	}
	rooms, floors := map[string]int{}, map[int]bool{}
	for _, f := range b.Floors {
		if f.Floor == 0 || f.Floor < -20 || f.Floor > 200 || floors[f.Floor] || len(f.Rooms) == 0 {
			return bad("floor %d is out of range, repeated or has no rooms", f.Floor)
		}
		floors[f.Floor] = true
		for _, r := range f.Rooms {
			if !planText(r, 16) {
				return bad("room %q needs 1 to 16 characters without , / or quotes", r)
			}
			if _, twice := rooms[r]; twice {
				return bad("room %s is there twice", r)
			}
			rooms[r] = f.Floor
		}
	}
	if len(rooms) == 0 || len(rooms) > maxRooms {
		return bad("1 to %d rooms required", maxRooms)
	}
	return rooms, nil
}

// Buildings returns the list, then the buildings only known from devices.
func (f *Fleet) Buildings() []Building {
	f.mu.Lock()
	defer f.mu.Unlock()
	return append([]Building{}, f.buildingsLocked()...)
}

func (f *Fleet) buildingsLocked() []Building {
	out := slices.Clone(f.plan)
	typed := map[string]map[int][]string{}
	for _, d := range f.devs {
		if d.Building == "" || f.planned(d.Building) != nil {
			continue
		}
		if typed[d.Building] == nil {
			typed[d.Building] = map[int][]string{}
		}
		if d.Kind == KindLock {
			typed[d.Building][d.Floor] = append(typed[d.Building][d.Floor], d.Room)
		}
	}
	n := len(out)
	for id, floors := range typed {
		b := Building{ID: id, Name: id, Floors: []Floor{}}
		for no, rooms := range floors {
			slices.Sort(rooms)
			b.Floors = append(b.Floors, Floor{no, rooms})
		}
		slices.SortFunc(b.Floors, func(a, b Floor) int { return a.Floor - b.Floor })
		out = append(out, b)
	}
	slices.SortFunc(out[n:], func(a, b Building) int { return strings.Compare(a.ID, b.ID) })
	return out
}

func (f *Fleet) planned(id string) *Building {
	for i := range f.plan {
		if f.plan[i].ID == id {
			return &f.plan[i]
		}
	}
	return nil
}

// AddBuilding puts a new building on the list. The ID is the campus and the
// name, so "1" may exist on every campus.
func (f *Fleet) AddBuilding(b Building) (Building, error) {
	b.ID = strings.TrimSpace(b.Campus + " " + b.Name)
	f.mu.Lock()
	defer f.mu.Unlock()
	for _, o := range f.buildingsLocked() {
		if o.ID == b.ID {
			return Building{}, fmt.Errorf("%w: %s exists", ErrPlanConflict, b.ID)
		}
	}
	return f.putBuilding(b)
}

// SetBuilding changes campus, name and rooms of a building on the list, or
// completes one that is only known from its devices. Every room with a lock
// has to stay.
func (f *Fleet) SetBuilding(b Building) (Building, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	if !slices.ContainsFunc(f.buildingsLocked(), func(o Building) bool { return o.ID == b.ID }) {
		return Building{}, ErrPlanUnknown
	}
	return f.putBuilding(b)
}

func (f *Fleet) putBuilding(b Building) (Building, error) {
	rooms, err := b.check()
	if err != nil {
		return Building{}, err
	}
	for _, o := range f.buildingsLocked() {
		if o.ID != b.ID && o.Campus == b.Campus && o.Name == b.Name {
			return Building{}, fmt.Errorf("%w: %s exists", ErrPlanConflict, strings.TrimSpace(b.Campus+" "+b.Name))
		}
	}
	var missing []string
	moved := map[*Device]int{} // floors typed wrong at the door
	for _, d := range f.devs {
		if d.Kind != KindLock || d.Building != b.ID {
			continue
		}
		if floor, ok := rooms[d.Room]; !ok {
			missing = append(missing, d.Room)
		} else if floor != d.Floor {
			moved[d] = d.Floor
		}
	}
	if len(missing) > 0 {
		slices.Sort(missing)
		return Building{}, fmt.Errorf("%w: these rooms have a lock and must stay: %s", ErrPlanConflict, strings.Join(missing, " "))
	}
	b.Listed = true
	b.Floors = slices.Clone(b.Floors)
	slices.SortFunc(b.Floors, func(a, b Floor) int { return a.Floor - b.Floor })
	before := f.plan
	f.plan = slices.Clone(f.plan)
	if p := f.planned(b.ID); p != nil {
		*p = b
	} else {
		f.plan = append(f.plan, b)
	}
	for d := range moved {
		d.Floor = rooms[d.Room]
	}
	if err := f.save(); err != nil {
		f.plan = before
		for d, floor := range moved {
			d.Floor = floor
		}
		return Building{}, err
	}
	return b, nil
}

// DeleteBuilding takes an empty building off the list.
func (f *Fleet) DeleteBuilding(id string) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	if f.planned(id) == nil {
		return ErrPlanUnknown
	}
	if f.inBuilding(id) {
		return fmt.Errorf("%w: locks or gateways are installed there", ErrPlanConflict)
	}
	before := f.plan
	f.plan = slices.DeleteFunc(slices.Clone(f.plan), func(b Building) bool { return b.ID == id })
	if err := f.save(); err != nil {
		f.plan = before
		return err
	}
	return nil
}

func (f *Fleet) inBuilding(id string) bool {
	for _, d := range f.devs {
		if d.Building == id {
			return true
		}
	}
	return false
}

// place refuses a building or room that is not on the list, so a typing
// mistake at the door cannot create a second building. Without a list, and in
// a building that was in use before there was one, anything goes as before.
// room is empty for a gateway: it hangs in a corridor.
func (f *Fleet) place(building string, floor int, room string) error {
	b := f.planned(building)
	switch {
	case b == nil && len(f.plan) > 0 && !f.inBuilding(building):
		return fmt.Errorf("building %s is not on the building list", building)
	case b == nil || room == "":
		return nil
	}
	for _, fl := range b.Floors {
		if fl.Floor == floor && slices.Contains(fl.Rooms, room) {
			return nil
		}
	}
	return fmt.Errorf("room %s on floor %d is not on the building list of %s", room, floor, building)
}
