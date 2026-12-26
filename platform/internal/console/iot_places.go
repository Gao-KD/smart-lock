package console

import (
	"errors"
	"fmt"
	"log"
	"net/http"

	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
)

// The building list: which campuses, buildings, floors and rooms there are.
// See internal/fleet/plan.go.

type buildingBody struct {
	Campus string        `json:"campus"`
	Name   string        `json:"name"`
	Floors []fleet.Floor `json:"floors"`
}

func (a *iotAPI) buildingList(w http.ResponseWriter, _ *http.Request) {
	writeJSON(w, 200, a.fl.Buildings())
}

func (a *iotAPI) buildingAdd(w http.ResponseWriter, r *http.Request) {
	var b buildingBody
	if strictBody(w, r, &b) {
		v, err := a.fl.AddBuilding(fleet.Building{Campus: b.Campus, Name: b.Name, Floors: b.Floors})
		a.buildingReply(w, r, 201, v, err)
	}
}

func (a *iotAPI) buildingSet(w http.ResponseWriter, r *http.Request) {
	var b buildingBody
	if strictBody(w, r, &b) {
		v, err := a.fl.SetBuilding(fleet.Building{ID: r.PathValue("building"), Campus: b.Campus, Name: b.Name, Floors: b.Floors})
		a.buildingReply(w, r, 200, v, err)
	}
}

func (a *iotAPI) buildingDelete(w http.ResponseWriter, r *http.Request) {
	if err := a.fl.DeleteBuilding(r.PathValue("building")); err != nil {
		a.buildingReply(w, r, 0, fleet.Building{}, err)
		return
	}
	w.WriteHeader(204)
}

func (a *iotAPI) buildingReply(w http.ResponseWriter, r *http.Request, code int, b fleet.Building, err error) {
	switch {
	case errors.Is(err, fleet.ErrPlanInvalid):
		http.Error(w, err.Error(), 400)
	case errors.Is(err, fleet.ErrPlanUnknown):
		http.Error(w, err.Error(), 404)
	case errors.Is(err, fleet.ErrPlanConflict):
		http.Error(w, err.Error(), 409)
	case err != nil:
		log.Printf("iot buildings: %v", err)
		http.Error(w, "storage error", 500)
	default:
		n := 0
		for _, f := range b.Floors {
			n += len(f.Rooms)
		}
		note(r, fmt.Sprintf("%s: campus %q, name %q, %d floors, %d rooms", b.ID, b.Campus, b.Name, len(b.Floors), n))
		writeJSON(w, code, b)
	}
}

// staffBuildings is the list for the phone at the door, with the rooms that
// have a lock already.
func (a *iotAPI) staffBuildings(w http.ResponseWriter, _ *http.Request) {
	type view struct {
		fleet.Building
		Taken []string `json:"taken"`
	}
	taken := map[string][]string{}
	for _, d := range a.fl.List(fleet.KindLock, "") {
		if d.Building != "" {
			taken[d.Building] = append(taken[d.Building], d.Room)
		}
	}
	out := []view{}
	for _, b := range a.fl.Buildings() {
		out = append(out, view{b, append([]string{}, taken[b.ID]...)})
	}
	writeJSON(w, 200, out)
}
