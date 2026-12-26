package console

import "testing"

func TestIoTBuildings(t *testing.T) {
	b := newAccessBench(t, true)
	const list = "/iot/v1/buildings"
	if v := b.list(list, testPartner); len(v) != 1 || v[0]["building"] != "A" || v[0]["listed"] != false {
		t.Fatal(v)
	}
	body := `{"campus":"东校区","name":"1号楼","floors":[{"floor":1,"rooms":["101","102"]}]}`
	b.req("POST", list, testPartner, body, 401) // an integrator only reads it
	if v := b.req("POST", list, testOps, body, 201); v["building"] != "东校区 1号楼" {
		t.Fatal(v)
	}
	b.req("POST", list, testOps, body, 409)
	b.req("PUT", list+"/B", testOps, body, 404)
	b.req("PUT", list+"/A", testOps, `{"name":"A","floors":[]}`, 400)
	b.req("PUT", list+"/A", testOps, `{"campus":"西校区","name":"1号楼","floors":[{"floor":2,"rooms":["201","202"]}]}`, 200)
	b.req("DELETE", list+"/A", testOps, "", 409)

	// The integrating system goes on with the building it knows.
	b.req("POST", "/iot/v1/access", testPartner, `{"items":[{"building":"A","room":"201","action":"grant","user_id":45,"kind":"phone","valid_to":"2035-01-01T00:00:00Z"}]}`, 202)

	tech := b.apiKey("crew", "installer")
	for _, v := range b.list("/mobile/v1/staff/buildings", tech) {
		if taken := v["taken"].([]any); (v["building"] == "A") != (len(taken) == 1) {
			t.Fatal(v)
		}
	}
	b.req("POST", "/api/fleet/install", tech, `{"code":"`+spareID+`","building":"东校区 1号楼","floor":1,"room":"103"}`, 409)
	b.req("POST", "/api/fleet/install", tech, `{"code":"`+spareID+`","building":"东校区 1号楼","floor":1,"room":"102"}`, 200)
	b.req("DELETE", list+"/%E4%B8%9C%E6%A0%A1%E5%8C%BA%201%E5%8F%B7%E6%A5%BC", testOps, "", 409)
}
