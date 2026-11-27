# Chemistry Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** A BotW-style chemistry layer for dk_voxel. Per-voxel temperature, wetness, charge and fire run near
viewers, and when they cross a material's thresholds they reshape the terrain: wood burns away, ice melts,
grass scorches. Torn fragments take part as whole objects.

**Architecture:** There is a Godot-free simulation (`dkv::chem::Sim`) over sparse per-chunk float fields. Its
states and rules are separate files in one folder, and SConscript generates their registry. It ticks on its own
thread. The main thread only sends it queued ops and reads its last published snapshot. Threshold crossings come
back as cell changes, which the main thread applies as one batched edit 4 times a second, through the normal
remesh, collision, save and `terrain_edited` path. A 3D texture around the nearest viewer carries the look to the
terrain shader.

**Tech Stack:** C++17, godot-cpp (Godot 4.7), SCons, Jolt, GDScript for the demo and tests.

**Spec:** `docs/superpowers/specs/2026-11-26-chemistry-design.md`

## Global Constraints

- Godot 4.7, godot-cpp pinned in `build.sh`, C++17, SCons. No new dependencies.
- The chemistry core (`src/core/chemistry/`) is Godot-free and builds into the host `selftest`.
- The voxel format stays 2 bytes per voxel and the save format is unchanged. Transient state is never saved.
- 1080p 60 fps p99 on the M1 (`benchmarks/bench_render.gd`) holds, including with a grove burning near the player.
- Only shape and material changes remesh. A voxel getting wet or warm never does.
- No state changes terrain outside the viewers' `chemistry_distance`.
- The main thread never waits on a chemistry tick.
- Adding a state means adding files to `src/core/chemistry/rules/`. No shared file is edited.
- `./build.sh --test` and `godot --headless --path . -s tests/run_tests.gd` pass after every task.
- Every chemistry material property defaults to inert, so existing material sets behave exactly as before.

## Review Focus

1. **A dig or build hits a cell while a transition for it is pending.** The pending transition must not undo
   the edit. `apply_cells` skips any cell whose current material or solidity no longer matches. Tested in Task 3.
2. **`reset()` or freeing the world while the chemistry thread is mid-tick.** There must be no crash, and no
   transition from the old generation may land in the new world. Tested in Task 6.
3. **The game frees a fragment's body without calling `untrack_fragment`.** The fragment is dropped quietly.
   Tested in Task 7.
4. **A world whose material set has no chemistry properties.** An element on it changes nothing, every cell
   returns to rest, and no chemistry chunks remain. Tested in Task 6.
5. **Bad element input.** An unknown field name in `values` gives an error and that key is ignored; a lifetime
   ≤ 0 gives an error and returns -1. Tested in Task 6.

---

## File structure

```
addons/dk_voxel/
  SConscript                         # + chem registry generator, rule files, build/gen on CPPPATH
  SConstruct                         # selftest builds the chemistry core + rules + generated registry
  tools/gen_chem_registry.py         # the generator (imported by SConscript; testable alone)
  src/core/chemistry/
    chem.h                           # FieldDef, MaterialProps, Element, Body, Cell access, DKV_CHEM_* macros
    sim.h / sim.cpp                  # Sim: chunk storage, active set, zones, elements, bodies, tick, outputs
    rules/10_temperature.cpp         # field temperature; conduction + relaxation of every field
    rules/20_wetness.cpp             # field wetness; drying, heat spent on drying
    rules/30_fire.cpp                # fields burn, fire_strength; ignition, burning, radiant heat, burn-out
    rules/40_charge.cpp              # field charge; wavefront along conductors, Joule heating
    rules/50_phase.cpp               # melt / freeze transitions
  build/gen/chem_registry.gen.h      # generated: enum FieldId {F_temperature, ...}, FIELD_COUNT
  build/gen/chem_registry.gen.cpp    # generated: FIELDS[], RULES[] in file-name order
  src/core/voxel_volume.{h,cpp}      # + copy_chunk(), apply_cells()
  src/core/voxel_materials.{h,cpp}   # + chemistry properties on VoxelMaterialDef, apply_chem_props()
  src/core/voxel_resources.{h,cpp}   # + VoxelViewer.chemistry_distance
  src/core/voxel_chemistry.{h,cpp}   # Godot side: ChemState, thread, ops, snapshot, texture, bindings
  src/core/voxel_world.{h,cpp}       # + properties, element/fragment API, signal, _process hook
  src/core/voxel_world_state.h       # + std::unique_ptr<ChemState> chem
  voxel_terrain.gdshaderinc          # + chem_tex sampling and the four looks
  src/selftest.cpp                   # + chemistry sections
tests/run_tests.gd                   # + chemistry sections
demo/…                               # materials, tools, flames, hut, grab tracking (Task 9)
benchmarks/bench_render.gd           # + "fire" play phase (Task 10)
```

---

### Task 1: Rules folder and the generated registry

**Files:**
- Create: `addons/dk_voxel/tools/gen_chem_registry.py`, `addons/dk_voxel/src/core/chemistry/chem.h`, `addons/dk_voxel/src/core/chemistry/rules/10_temperature.cpp` (field only; the rule body comes in Task 2)
- Modify: `addons/dk_voxel/SConscript`, `addons/dk_voxel/SConstruct`, `addons/dk_voxel/src/selftest.cpp`

**Interfaces:**
- Produces, in `chem.h` (namespace `dkv::chem`):
  ```cpp
  struct MaterialProps; struct World; class Sim;            // defined in Task 2
  struct FieldDef {
      const char *name;
      float relax;                                          // per second, deviation *= exp(-relax*dt)
      float epsilon;                                        // |deviation| below this = at rest
      float (*rest)(const MaterialProps &, const World &);  // nullptr = 0
      float (*conductance)(const MaterialProps &);          // nullptr = does not conduct
  };
  using RuleFn = void (*)(Sim &, float dt);
  struct RuleDef { const char *name; RuleFn fn; };
  #define DKV_CHEM_FIELD(id, ...)  extern const ::dkv::chem::FieldDef chem_field_##id; const ::dkv::chem::FieldDef chem_field_##id{#id, __VA_ARGS__}
  #define DKV_CHEM_RULE(id)        void chem_rule_##id(::dkv::chem::Sim &sim, float dt)  // followed by the body
  extern const FieldDef *const FIELDS[];   // generated, index = FieldId
  extern const RuleDef RULES[];            // generated, file-name order
  extern const int RULE_COUNT;
  ```
- Produces, generated `chem_registry.gen.h`: `namespace dkv::chem { enum FieldId : int { F_<id>..., FIELD_COUNT }; }`, with fields in file-name order and in order of appearance within a file. Rule files include it as `"chem_registry.gen.h"`.
- Produces, `gen_chem_registry.py`: `generate(rule_files: list[str], out_dir: str) -> None`. It scans with the regexes `DKV_CHEM_FIELD\(\s*(\w+)` and `DKV_CHEM_RULE\(\s*(\w+)\)`, sorts files by basename, and writes both files only when their content differs from what's on disk. It errors on duplicate ids and on file names without a numeric `NN_` prefix.

- [ ] **Step 1: Write the failing selftest section**

```cpp
printf("chemistry registry\n");
{
    CHECK(chem::FIELD_COUNT >= 1, "no fields");
    CHECK(std::string(chem::FIELDS[chem::F_temperature]->name) == "temperature", "field name %s", chem::FIELDS[chem::F_temperature]->name);
    for (int i = 0; i < chem::FIELD_COUNT; i++) CHECK(chem::FIELDS[i] != nullptr, "null field %d", i);
}
```

- [ ] **Step 2: Run it to see it fail**

Run: `cd addons/dk_voxel && ./build.sh --test`
Expected: compile error, `chem_registry.gen.h` not found.

- [ ] **Step 3: Write the generator and hook it into the build**

- In SConscript: `rule_files = sorted(Glob("src/core/chemistry/rules/*.cpp"))`. Call `generate()` at SConscript read time, a plain Python call that is cheap and idempotent, writing into `build/gen/`. `env.Append(CPPPATH=[here.Dir("build/gen")])`. Add `core/chemistry/sim.cpp` (from Task 2; for now just the rule files), every rule file and `build/gen/chem_registry.gen.cpp` to `sources`.
- Return the rule and generated file list too, so SConstruct can reuse it: `Return("sources", "src", "chem_sources")`, where `chem_sources` is a list of paths relative to `addons/dk_voxel/` (the core `sim.cpp`, the rules and the generated cpp). Update the header comment's example to match.
- In SConstruct, add `build/gen` to the selftest env's CPPPATH and add `chem_sources` (through the `build/test` variant dir, with the generated file straight from `build/gen`) to the selftest program.
- In `10_temperature.cpp`, add only `DKV_CHEM_FIELD(temperature, 0.05f, 0.5f, nullptr, nullptr);`. The rest and conductance functions arrive in Task 2.

- [ ] **Step 4: Run it to see it pass**

Run: `cd addons/dk_voxel && ./build.sh --test`
Expected: `chemistry registry` with no FAIL lines, and the existing sections unchanged.

- [ ] **Step 5: Check that a new file needs no other edit**

Add a throwaway `rules/99_probe.cpp` containing `DKV_CHEM_FIELD(probe, 0, 1, nullptr, nullptr);` and rebuild. `chem::F_probe` should exist and `FIELD_COUNT` should grow by one. Then delete the file and rebuild, and the generated files should go back to what they were. Running `./build.sh` twice with no changes must not recompile the generated cpp. That second build's output lists no `Compiling … chem_registry.gen.cpp`.

- [ ] **Step 6: Commit**

```bash
git add addons/dk_voxel/{SConscript,SConstruct,tools/gen_chem_registry.py,src/core/chemistry,src/selftest.cpp}
git commit -m "feat(chem): rules folder with a build-generated registry"
```

---

### Task 2: The simulation core: storage, elements, conduction, zones

**Files:**
- Create: `addons/dk_voxel/src/core/chemistry/sim.h`, `sim.cpp`
- Modify: `chem.h` (the full MaterialProps/World), `rules/10_temperature.cpp`, `src/core/voxel_volume.{h,cpp}`, `src/selftest.cpp`, `SConscript` (add `core/chemistry/sim.cpp` to `sources` and `chem_sources`)

**Interfaces:**
- Consumes: Task 1's `FieldDef`, `FIELDS`, `RULES`, `FieldId`.
- Produces, in `chem.h`:
  ```cpp
  constexpr int16_t REMOVE = -1;
  struct MaterialProps {            // inert defaults
      float heat_capacity = 1, thermal_conductivity = 0, electrical_resistivity = INFINITY;
      float rest_temperature = NAN; // NaN = World::ambient
      float ignition_temperature = NAN, burn_duration = 0, burn_temperature = 0, fire_spread = 0;
      int16_t burnt_material = REMOVE;
      float melt_temperature = NAN;  int16_t melted_material = REMOVE;
      float freeze_temperature = NAN; int16_t frozen_material = REMOVE;
  };
  struct World { float ambient = 20, charge_speed = 8; size_t cell_cap = 200000; };
  struct Zone { Vec3 center; float radius; };              // volume space, metres
  struct Element { Shape shape; Vec3 center, half; float basis[9]; float target[FIELD_COUNT]; uint64_t mask; float rate, life; };
  struct CellChange { int x, y, z; uint8_t from; int16_t to; };  // to = REMOVE or a material id
  ```
- Produces, in `sim.h`: `class Sim`
  ```cpp
  explicit Sim(float cell);
  MaterialProps props[256]; World world;
  int add_element(const Element &);  void move_element(int id, Vec3 center, const float basis[9]);  void remove_element(int id);
  // One tick. `vol` is read through copy_chunk only. Appends transitions to `out`.
  void tick(const Volume &vol, const std::vector<Zone> &zones, float dt, std::vector<CellChange> &out);
  // Rule-facing API (rules iterate and edit cells through these):
  template <class F> void each_active(F &&f);  // f(Cell &)
  struct Cell { int x, y, z; uint8_t material; float *v; /* v[FIELD_COUNT], deviations */ const MaterialProps &p; };
  float absolute(const Cell &, FieldId) const;  void set_absolute(Cell &, FieldId, float);
  Cell *neighbor(const Cell &, int dx, int dy, int dz);   // null when air or chunk not copied
  void activate(int x, int y, int z);                     // marks a solid cell active (creates storage)
  void transition(const Cell &, int16_t to);
  float field(int x, int y, int z, FieldId f) const;       // deviation, 0 if no storage (tests, snapshot)
  size_t chunk_count() const;  size_t active_count() const;
  ```
- Produces, in `Volume`: `bool copy_chunk(int cx, int cy, int cz, Voxel out[CHUNK * CHUNK * CHUNK]) const;` (one shared lock, false if missing). Index layout `x + 16 * (y + 16 * z)` within the chunk.

Behaviour pinned by the spec:
- Only solid voxels (`d >= 128`) hold state. Each tick, cells that have become air drop their state, and a chunk whose `copy_chunk` reports it missing (unloaded) drops all of its storage. The fire goes out, and what it already burned stays burned.
- A cell is active while any field's |deviation| ≥ its `epsilon`, or while `burn > 0` (Task 3). A chunk with no active cells frees its storage.
- Tick order: elements write → `RULES` in order → collect transitions. Conduction and relaxation are the first rule (`10_temperature.cpp`).
- Elements write `v += (target − v) * min(1, rate·dt)` on absolute values (`set_absolute`) for every field in `mask`, into each solid cell whose centre is inside the shape. If no cell centre is inside, the cell holding the shape's centre gets the write. Every element's `life` counts down each tick, inside zones or not, and it is removed at ≤ 0. Only cells inside some zone are written or stepped.
- Cell cap: when more than `world.cell_cap` active cells are inside zones, the ones farthest from every zone centre are skipped for that tick.
- Conduction, for each field with `conductance`: for each active cell and each of its 6 solid neighbours, `k = min(cond(a), cond(b)) * dt`, clamped so `k / heat_capacity ≤ 1/6`. Then `dv_a += k * (v_b − v_a) / heat_capacity_a`, which is a difference of *deviations*, so ice resting at −10 next to stone resting at 20 does not exchange. A neighbour without storage counts as deviation 0 and is activated if the flow into it exceeds `epsilon`. Then relaxation: `v *= exp(−relax·dt)`.
- `temperature`: `rest = isnan(p.rest_temperature) ? w.ambient : p.rest_temperature`, `conductance = p.thermal_conductivity`.

- [ ] **Step 1: Write the failing selftest section**

```cpp
printf("chemistry core\n");
{
    Volume v(2, 2, 2, 0.5f);
    v.edit(BOX, BUILD, {8, 8, 8}, {6, 6, 6}, ID, 1, 0, 1, false);   // material 1 = "stone", 2..14 m solid
    chem::Sim s(0.5f);
    s.props[1].thermal_conductivity = 2.0f;
    std::vector<chem::Zone> z{{{8, 8, 8}, 40}};
    std::vector<chem::CellChange> out;
    chem::Element e{SPHERE, {8, 14, 8}, {0.6f, 0.6f, 0.6f}, {1,0,0,0,1,0,0,0,1}, {}, 1ull << chem::F_temperature, 4.0f, 1.0f};
    e.target[chem::F_temperature] = 600;
    s.add_element(e);
    for (int i = 0; i < 10; i++) s.tick(v, z, 0.1f, out);
    float hot = s.field(16, 27, 16, chem::F_temperature), far = s.field(16, 6, 16, chem::F_temperature);
    CHECK(hot > 200, "element did not heat its cells: %.1f", hot);
    CHECK(s.field(17, 27, 16, chem::F_temperature) > 0, "no conduction to a neighbour");
    CHECK(far == 0, "far cell changed: %.2f", far);
    CHECK(s.field(16, 29, 16, chem::F_temperature) == 0, "air cell holds state");
    for (int i = 0; i < 2000; i++) s.tick(v, z, 0.1f, out);          // element expired; relax to rest
    CHECK(s.chunk_count() == 0 && s.active_count() == 0, "settled world keeps %zu chunks", s.chunk_count());
    CHECK(out.empty(), "inert material transitioned");

    chem::Sim q(0.5f);                                            // outside every zone: nothing happens
    q.add_element(e);
    q.tick(v, {{{100, 100, 100}, 5}}, 0.1f, out);
    CHECK(q.active_count() == 0, "stepped outside the zones");

    chem::Sim r(0.5f);                                            // own rest temperature: ice stays
    r.props[1].rest_temperature = -10; r.props[1].melt_temperature = 0; r.props[1].thermal_conductivity = 2;
    for (int i = 0; i < 50; i++) r.tick(v, z, 0.1f, out);
    CHECK(r.active_count() == 0 && out.empty(), "ice at rest became active");
}
```

- [ ] **Step 2: Run it to see it fail** — `./build.sh --test`, which fails to compile because `Sim` is undefined.

- [ ] **Step 3: Implement `Volume::copy_chunk` and `Sim`, and fill in `10_temperature.cpp`'s rest, conductance and the conduction + relaxation rule (`DKV_CHEM_RULE(conduction)`, generic over `FIELDS`)**

Storage: `unordered_map<ChunkKey, std::unique_ptr<ChemChunk>>`, where `ChemChunk { float v[FIELD_COUNT][4096]; std::vector<uint16_t> active; std::bitset<4096> is_active; }`. At the start of each tick, copy the voxels of every chunk with storage, plus their face neighbours, once each through `copy_chunk`, so rules never take the Volume lock themselves.

- [ ] **Step 4: Run it to see it pass** — `./build.sh --test`, the `chemistry core` section passes and the rest are unchanged.

- [ ] **Step 5: Commit** — `git commit -m "feat(chem): sparse field simulation, elements, conduction"`

---

### Task 3: Wetness, fire, and transitions applied as edits

**Files:**
- Create: `rules/20_wetness.cpp`, `rules/30_fire.cpp`
- Modify: `src/core/voxel_volume.{h,cpp}`, `src/selftest.cpp`

**Interfaces:**
- Consumes: Task 2's `Sim` rule API, `CellChange`, `MaterialProps`.
- Produces, in `Volume`: `EditResult apply_cells(const std::vector<chem::CellChange> &changes);`. It takes one unique lock. A cell is skipped when its current material ≠ `from` or it is no longer solid (`d < 128`). `REMOVE` sets `d = 0`; a material id sets `m`. Hermite data on edges touching changed voxels is cleared, as `edit()` does for non-sharp edits. `removed[from] += d/255` for removals; `cmin/cmax` cover the changed chunks; `modified` is set.
- Produces, fields: `DKV_CHEM_FIELD(wetness, 0.05f, 0.001f, nullptr, nullptr)`, `DKV_CHEM_FIELD(burn, 0, 0.001f, nullptr, nullptr)`, and `DKV_CHEM_FIELD(fire_strength, 0.5f, 0.001f, nullptr, nullptr)`. On a cell that isn't burning, `fire_strength` is the strongest offer it has received.

Rules pinned by the spec, with constants named at the top of each file:
- `20_wetness` (`drying`): wetness relaxes at `0.05/s × (1 + max(0, T − ambient) / 50)`. While wetness > 0, temperature cannot go above 100 °C, and heat above 100 is turned into drying at `0.002` wetness per degree. This is why wet wood takes longer to catch.
- `30_fire` (`fire`):
  - **Ignition:** the cell ignites when `!isnan(ignition_temperature)`, absolute T ≥ ignition, wetness < `0.3` and offer ≥ `MIN_STRENGTH = 0.1`. On ignition, `burn = burn_duration` and `fire_strength = offer × fire_spread`.
  - **Burning** (`burn > 0`): T is pulled toward `burn_temperature` at rate 2/s. Every solid cell within `RADIANT_REACH = 1.5` cells (plus 1 extra cell straight up) is heated toward `burn_temperature` at `RADIANT_RATE × fire_strength` (8/s, measured — see `30_fire.cpp`), and its offer is raised to `max(offer, fire_strength)`. Wetness > `0.5` sets `burn = 0`, which puts the fire out. Otherwise `burn −= dt`, and when it reaches 0, `transition(cell, burnt_material)`. Radiant heat is applied after the burning pass and ignition runs in a pass after that, so a cell catches in the tick it is heated and a fire advances one generation per tick.
  - Ruling (fix round 1): `RADIANT_RATE` is a builder numeric default, not a pinned value — the design spec leaves "rates, thresholds, radiant reach" to the builder and fixes only the behaviours. Its value is measured against the column and grass bars and pinned by a selftest assertion on a neighbour's per-tick temperature rise.
  - Ruling (fix round 1): the grass test's cell size and `dt` are test-scale choices the plan does not pin. At the shipped 0.1 s tick the fire reaches 13.5 m (inside the 15 m bar) but 600 ticks is only 60 s, where the 0.05/s temperature relax needs ~140 s to settle (1310 active cells left); the test therefore runs at 0.25 s ticks. Re-pin when the tick or the settle bound is revised.
  - An element offers strength only through its `fire_strength` target. A plain hot element never ignites anything, because there is no offer. `// ponytail: hot non-burning sources never ignite; give them an offer if lava or hot metal should.`

- [ ] **Step 1: Write the failing selftest section** `chemistry fire`, using a wood material (`ignition 250, burn_duration 3, burn_temperature 700, fire_spread 1, conductivity 0.5, burnt REMOVE`), a grass material (`ignition 200, burn 1.5, burn_temperature 500, fire_spread 0.9, burnt → soil id`) and a soil material (inert):
  - `wood box lit by a fire element {temperature 600, fire_strength 1, life 1 s}` → transitions with `to == REMOVE`. After `apply_cells` and enough ticks, `get(x,y,z).d < 128` throughout the box, and `removed[wood] > 0`.
  - `wood column 1×1×20 cells lit at its base` → every cell is eventually removed (burns to the top).
  - `grass plane 120×120 cells, 2 cells deep, on soil, lit at its centre` → after 600 ticks, no cell farther than 15 m from the centre has changed, and some cell ≥ 6 m away has (spreads, then stops). `active_count() == 0` at the end.
  - `wet wood (element {wetness 1} first)` → the first ignition tick comes later than for dry wood under the same fire element.
  - `apply_cells skips a stale change`: after `edit(SPHERE, ERASE, …)` removes the cell, applying the old `CellChange` leaves the voxel untouched and `changed == false` (Review Focus 1).
- [ ] **Step 2: Run it to see it fail** — `./build.sh --test`.
- [ ] **Step 3: Implement `apply_cells`, `20_wetness.cpp`, `30_fire.cpp`.** The selftest drives the loop itself: tick, then `apply_cells(out)`, then `out.clear()`.
- [ ] **Step 4: Run it to see it pass** — `./build.sh --test`.
- [ ] **Step 5: Commit** — `git commit -m "feat(chem): wetness and fire rules; transitions as cell edits"`

---

### Task 4: Charge and phase changes

**Files:**
- Create: `rules/40_charge.cpp`, `rules/50_phase.cpp`
- Modify: `src/selftest.cpp`

**Interfaces:**
- Consumes: Task 2's API and Task 3's `fire_strength` offer.
- Produces: `DKV_CHEM_FIELD(charge, 5.0f, 0.01f, nullptr, nullptr)`, which decays fast and has its own spread instead of conduction.

Rules pinned by the spec:
- `40_charge` (`charge`):
  - Effective resistivity is `r_eff = r × (1 − 0.9 × wetness)`. A wet cell counts as at most `WET_RESISTIVITY = 5`. A cell conducts when `r_eff < CONDUCTS_BELOW = 10`.
  - **Spread:** each tick, run `world.charge_speed` sweeps over charged cells (> `0.05`). In each sweep, every conductive solid neighbour gets `max(own, c × exp(−0.1 × r_eff))`, and is activated when that is ≥ 0.05. A vein therefore fills at about `charge_speed` cells a tick: fast, but visibly travelling.
  - **Joule heating:** `T += charge × min(r_eff, 100) × 40 × dt`. A charged cell with charge > 0.5 offers `fire_strength 1`, so lightning sets wood alight.
- `50_phase` (`phase`): absolute T ≥ `melt_temperature` → `transition(melted_material)`. Absolute T ≤ `freeze_temperature` → `transition(frozen_material)`.

- [ ] **Step 1: Write the failing selftest section** `chemistry charge and phase`:
  - A 20-cell gold vein (`r = 0.1`) runs through stone (`r = INF`). A charge element `{charge 1, life 0.2 s}` sits at one end. The far end's charge is > 0.05 within `ceil(20 / charge_speed) + 1` ticks, and no stone cell ever has charge > 0.
  - Wood (`r = 50`, ignition 250) under a charge element ignites within 3 ticks.
  - Ice (`rest −10, melt 0, melted REMOVE, conductivity 1`) under a fire element `{temperature 600}` (no strength) gives `REMOVE` transitions. With no element, it gives none.
- [ ] **Step 2: Run it to see it fail.**
- [ ] **Step 3: Implement the two rule files.** No other file changes. This doubles as the check that adding a state is local.
- [ ] **Step 4: Run it to see it pass.**
- [ ] **Step 5: Commit** — `git commit -m "feat(chem): charge wavefront, Joule heating, melt and freeze"`

---

### Task 5: Fragments as whole bodies in the core

**Files:**
- Modify: `chem.h`, `sim.{h,cpp}`, `src/selftest.cpp`

**Interfaces:**
- Produces, in `Sim`:
  ```cpp
  struct Body { uint8_t material; Vec3 center; float radius; float v[FIELD_COUNT]; bool burned_out = false; };
  int add_body(uint8_t material, Vec3 center, float radius, const float init[FIELD_COUNT]);   // init = absolute values
  void move_body(int id, Vec3 center);  void remove_body(int id);
  const Body *body(int id) const;
  std::vector<int> take_burned_out();   // ids that burned out since the last call; their bodies are removed
  ```
- Behaviour, run every tick after elements and before `RULES`, only for bodies inside a zone:
  - **In:** each field of the body is pulled toward the mean absolute value of the solid cells inside its sphere, at rate 2/s. Its offer is raised to the strongest burning cell inside.
  - **Out:** while burning, the body writes into the cells inside its sphere like an element `{temperature: burn_temperature, fire_strength: body.fire_strength}` at rate 4/s.
  - **Own rules:** the body uses `props[material]`. It ignites under the same conditions as a cell, then `burn −= dt`. At 0 it is marked `burned_out`, reported by `take_burned_out()`, and removed. There's no shrinking.

- [ ] **Step 1: Write the failing selftest section** `chemistry bodies`:
  - A wood body with `init burn = 2` and `fire_strength 1`, sitting over a grass plane, makes grass under it ignite within 1 s of ticks. Its id is returned by `take_burned_out()` after about 2 s of ticks, and `body(id) == nullptr` after that.
  - A stone body over burning grass never burns.
  - A wood body at rest dropped onto burning wood ignites.
- [ ] **Step 2: Run it to see it fail.**
- [ ] **Step 3: Implement it.**
- [ ] **Step 4: Run it to see it pass.**
- [ ] **Step 5: Commit** — `git commit -m "feat(chem): fragments as whole chemical bodies"`

---

### Task 6: Godot integration: properties, thread, elements, edits, queries

**Files:**
- Create: `src/core/voxel_chemistry.{h,cpp}`
- Modify: `src/core/voxel_materials.{h,cpp}`, `src/core/voxel_resources.{h,cpp}`, `src/core/voxel_world.{h,cpp}`, `src/core/voxel_world_state.h`, `SConscript` (source list), `tests/run_tests.gd`

**Interfaces:**
- Consumes: `Sim` (Tasks 2–5), `Volume::apply_cells`.
- Produces, on `VoxelMaterialDef` (a "Chemistry" inspector group, `ADD_GROUP("Chemistry", "chem_")`):
  - `chem_heat_capacity`, `chem_thermal_conductivity`, `chem_electrical_resistivity` (`-1` = insulator, i.e. INF)
  - `chem_rest_temperature`, `chem_ignition_temperature`, `chem_melt_temperature` and `chem_freeze_temperature`, where NaN in the core is exposed as `chem_*_enabled` bools next to them
  - `chem_burn_duration`, `chem_burn_temperature`, `chem_fire_spread`
  - `chem_burnt_material`, `chem_melted_material`, `chem_frozen_material` (int, `-1` = removed)
  - Every default is inert. `dkv::apply_chem_props(WorldState &)` copies them into `Sim::props`, wherever `apply_material_rules` is called today.
- Produces, on `VoxelViewer`: `chemistry_distance` (float, default 20.0). Carried in `WorldState::Viewer`.
- Produces, on `VoxelWorld`:
  - Properties: `chemistry_enabled` (true), `ambient_temperature` (20.0), `chemistry_rate` (10.0 Hz), `charge_speed` (8.0 cells per tick)
  - `int add_element_sphere(Vector3 center, float radius, Dictionary values, float lifetime, float rate = 4.0)`
  - `int add_element_box(Transform3D xf, Vector3 half, Dictionary values, float lifetime, float rate = 4.0)`
  - `void move_element(int id, Transform3D xf)` and `void remove_element(int id)`
  - `Dictionary get_chemistry(Vector3 pos)`: `{temperature, wetness, charge, fire_strength, burning: bool}`. Temperature is absolute. Values are decoded from the last snapshot's texture (Task 8 encoding). Rest values come back when the point is outside it.
  - `PackedVector3Array get_burning_points(AABB aabb, int max_points = 256)`
  - `terrain_edited` results from chemistry carry `"chemistry": true`.
- Produces, `ChemState` (in `voxel_chemistry.h`):
  - The `Sim`, a dedicated `std::thread`, and an op queue (mutex + vector) for element add/move/remove, body ops, prop updates and zones.
  - A double-buffered `Snapshot { uint64_t gen; std::vector<CellChange> changes; std::vector<uint8_t> tex; Vector3i tex_origin; int tex_side; std::vector<Vector3> burning; std::vector<BodyOut> bodies; std::vector<int> burned_out; }`.
  - Element ids are handed out on the main thread, so `add_*` returns at once.
- `_process` hook (added to `VoxelWorld::_process` after `update_viewers`):
  - Push zones, one per viewer: centre and `chemistry_distance`.
  - Take the latest snapshot and drop it if `gen != st->generation` (Review Focus 2).
  - Accumulate `changes` and apply them every 0.25 s as one `apply_cells` batch, bumping chunk versions like `do_edit` does. Emit `terrain_edited(aabb of the changed cells, {changed, removed, volume, chemistry: true})`.
- `reset()` and `NOTIFICATION_PREDELETE` stop and join the thread before the Volume is dropped. `reset()` starts a fresh `Sim`.

- [ ] **Step 1: Write the failing `run_tests.gd` sections** (added before the final summary, using the existing `check`/`await_ready` helpers):
  - `chemistry: wooden box burns away`: a bounded world with a material set where id 1 is wood (the Task 3 values). `build_box` a 2 m wooden box, then `add_element_sphere(top, 0.6, {temperature = 600.0, fire_strength = 1.0}, 2.0)`. Within 900 frames, `get_density(box centre) < 0.5`, `terrain_edited` fired with `result.chemistry == true`, and a ball dropped where the box was falls through to the ground.
  - `chemistry: pause and resume`: light the box, move the viewer 200 m away (beyond `chemistry_distance`), wait 300 frames, and the box is still solid. Bring the viewer back and it burns away.
  - `chemistry: burned terrain persists`: on an endless world with `save_directory`, burn a box, move the viewer far enough to unload it, return, and it's still gone.
  - `chemistry: inert materials` (Review Focus 4): the default demo-less material set, a hot element on stone, and after 600 frames `get_chemistry(p).temperature` is back within 1° of ambient and no `terrain_edited` came from chemistry.
  - `chemistry: bad input` (Review Focus 5): `add_element_sphere(p, 1, {nonsense = 1.0}, 1.0)` returns an id ≥ 0 and logs an error. `add_element_sphere(p, 1, {temperature = 600.0}, 0.0)` returns -1.
  - `chemistry: reset mid-fire` (Review Focus 2): light the box, `reset()` within 5 frames, run 300 frames, and the new world's box spot equals the generator's terrain with no chemistry edits.
- [ ] **Step 2: Run it to see it fail** — `./build.sh && cd ../.. && godot --headless --path . -s tests/run_tests.gd`, which fails because the methods don't exist.
- [ ] **Step 3: Implement it.** The thread loop waits `1 / chemistry_rate`, swaps in queued ops, ticks, and publishes a snapshot. The snapshot texture is the encoding pinned in Task 8, filled for the cube around the nearest viewer.
- [ ] **Step 4: Run it to see it pass**, and confirm every pre-existing section still passes.
- [ ] **Step 5: Commit** — `git commit -m "feat(chem): VoxelWorld chemistry: thread, elements, edits, queries"`

---

### Task 7: Fragments in Godot

**Files:**
- Modify: `src/core/voxel_world.{h,cpp}` (VoxelFragment, tear/merge), `src/core/voxel_chemistry.{h,cpp}`, `tests/run_tests.gd`

**Interfaces:**
- Consumes: Task 5's body API and Task 6's snapshot.
- Produces, on `VoxelFragment`:
  - `float get_temperature()`, `get_wetness()`, `get_charge()`, `bool is_burning()`, all updated from each snapshot.
  - `Color get_chem_color()`, the Task 8 encoding of its whole-object state.
  - Its chemistry material is the dominant id by volume in `materials`.
- Produces, on `VoxelWorld`:
  - `void track_fragment(Ref<VoxelFragment> fragment, Node3D *node)` and `void untrack_fragment(Ref<VoxelFragment> fragment)`. Each frame the world reads `node` through an `ObjectID`, and when the node is gone it untracks (Review Focus 3).
  - The body's radius is half the largest side of the fragment mesh's AABB.
  - Signal `fragment_burned_out(fragment: VoxelFragment)`, emitted once. The fragment is untracked afterwards.
- `tear_sphere` sets the fragment's initial state from the snapshot cells inside the ball:
  - mean absolute temperature, wetness and charge
  - burning if ≥ 25 % of those solid cells are burning, with `burn = burn_duration` of the dominant material and the mean `fire_strength`
- `merge_fragment` queues a write of the fragment's state into the cells it builds. The write is an element of the merged grid's box, life one tick. So a burning fragment fused into wood keeps burning.

- [ ] **Step 1: Write the failing `run_tests.gd` sections:**
  - `chemistry: torn burning fragment burns out`: light a wooden wall and wait until `get_chemistry(p).burning` is true. Tear a sphere there, then `track_fragment(f, body)`. Expect `f.is_burning()`, then `fragment_burned_out(f)` within `burn_duration + 2` s.
  - `chemistry: burning fragment ignites grass`: on a grass slab, move a tracked burning fragment's body onto it. Within 120 frames `get_chemistry(under it).burning` is true.
  - `chemistry: freed body is untracked`: track a fragment, `queue_free` the body, run 30 frames, and there's no error and no signal.
- [ ] **Step 2: Run it to see it fail.**
- [ ] **Step 3: Implement it.**
- [ ] **Step 4: Run it to see it pass.**
- [ ] **Step 5: Commit** — `git commit -m "feat(chem): torn fragments burn, ignite terrain, burn out"`

---

### Task 8: The look: chemistry texture and shader

**Files:**
- Modify: `src/core/voxel_chemistry.cpp`, `src/core/voxel_world.{h,cpp}`, `addons/dk_voxel/voxel_terrain.gdshaderinc`, `tests/run_tests.gd`

**Interfaces:**
- **Encoding (RGBA8):**
  - R = `clamp((T + 64) / 4, 0, 255)`, which covers −64 to 956 °C
  - G = `wetness × 255`
  - B = `burning ? max(1, fire_strength × 255) : 0`
  - A = `min(charge, 1) × 255`
  - The same encoding feeds `get_chem_color()` and `get_chemistry()` (Task 6).
- **Texture:** the side is `min(128, ceil(2 × max chemistry_distance / cell_size) + 2)` cells, centred on the nearest viewer. The origin is snapped to whole cells.
  - One `ImageTexture3D` is re-uploaded in full, only on snapshots that changed it. Godot has no partial 3D update. `// ponytail: one texture around the nearest viewer; one per viewer if split-screen arrives.`
  - It's pushed with `rs->material_set_param` (never `set_shader_parameter`) to `material` and the fragment material, as `chem_tex`, `chem_origin` (vec3, world space) and `chem_size` (float, metres).
  - `Ref<Texture3D> get_chemistry_texture()` is exposed for tests.
- **Shader:** `uniform sampler3D chem_tex : filter_linear; uniform vec3 chem_origin; uniform float chem_size; instance uniform vec4 chem_instance;`. When `object_space`, it uses `chem_instance`; otherwise it samples `chem_tex` at the world position. Outside the cube it reads rest. The looks:
  - wet darkens albedo by up to 35 % and lowers roughness by up to 60 %
  - heat above 300 °C adds an orange-red emission ramp
  - burning adds a flickering orange emission scaled by B
  - charge adds a flickering blue-white rim
  - Exact curves are the implementer's. The cel variant includes the same code.

- [ ] **Step 1: Write the failing `run_tests.gd` section** `chemistry: texture`: heat one cell with an element, wait 30 frames, then `get_chemistry_texture()` exists and has the expected size. When the renderer can read it back (the existing headless skip pattern), the texel at that cell has R > `(300 + 64) / 4`.
- [ ] **Step 2: Run it to see it fail.**
- [ ] **Step 3: Implement it.**
- [ ] **Step 4: Run it to see it pass. Then run windowed:** `godot --path . -- --shot=/tmp/chem.png` after Task 9's demo content, and look at it. Wet, hot and burning cells read correctly, and a wet voxel causes no remesh (the HUD job count stays at 0 while splashing).
- [ ] **Step 5: Commit** — `git commit -m "feat(chem): chemistry texture and terrain shader looks"`

---

### Task 9: Demo

**Files:**
- Modify: `demo/materials.tres`, `demo/voxel_tools.gd`, `demo/voxel_grab.gd`, `demo/main.gd`, `demo/main.tscn`
- Create: `demo/voxel_flames.gd` (one `GPUParticles3D` emitter fed from `get_burning_points` each 0.1 s)

**Interfaces:**
- Consumes: Tasks 6–8's API.
- **New material ids**, appended after the current last id. Look up the current count in `materials.tres` and keep the total ≤ 32.
  - **Wood**: ignition 250, burn 3 s at 700, spread 1.0, burns to removed, conductivity 0.5, resistivity 50.
  - **Ice**: rest −10, melts at 0 to removed, conductivity 1.
  - **Scorched soil**: inert, dark.
- **Existing materials:**
  - **Bark**: same as Wood.
  - **Leaves**: ignition 200, burn 1 s at 600, spread 1.0, burns to removed.
  - **Grass**: ignition 200, burn 1.5 s at 500, spread 0.9, burns to Scorched soil.
  - **Slop grass**: same as Grass.
  - **Gold**: resistivity 0.1, conductivity 3.
- **Tools** in `voxel_tools.gd`, on keys not already used (check the existing `match`). Each fires along the aim ray.
  - **Fire:** `add_element_sphere(hit, 0.6, {temperature = 600.0, fire_strength = 1.0}, 3.0)`
  - **Frost:** `{temperature = -40.0}`, radius 1.5, 3 s
  - **Splash:** `{wetness = 1.0}`, radius 2.0, 1 s
  - **Lightning:** `{charge = 1.0}`, radius 1.0, 0.2 s
  - Ice joins `build_materials`. The HUD controls line lists the new keys.
- **Grab:** `voxel_grab.gd` calls `world.track_fragment(f, body)` in `_spawn`. On `fragment_burned_out` it frees that body and drops it from `_held`/`_loose`. Each frame it sets `mi.set_instance_shader_parameter("chem_instance", f.get_chem_color())`.
- **Hut:** `main.gd` builds a 4 × 3 × 4 m wooden hut (walls, roof, doorway) next to the ruins in the procedural profile, using `build_box`/`dig_box` with Wood.

- [ ] **Step 1: Implement it**, then run `godot --path .` and play through each of these:
  - a fire arrow on the hut burns it down
  - a tree burns from bark to leaves
  - a grass fire stops after about 10–15 m
  - frost then fire on ice melts it
  - a wet wall resists fire longer
  - lightning on a gold vein travels along it
  - a torn burning plank thrown into grass lights it, then vanishes when it burns out
- [ ] **Step 2: Confirm the tests still pass:** `godot --headless --path . -s tests/run_tests.gd`.
- [ ] **Step 3: Commit** — `git commit -m "feat(demo): fire, frost, splash and lightning tools; wooden hut; flames"`

---

### Task 10: Benchmark and documentation

**Files:**
- Modify: `benchmarks/bench_render.gd`, `benchmarks/README.md`, `addons/dk_voxel/README.md`

- [ ] **Step 1: Add a `"fire"` play phase** to `play()` in the procedural profile, after `"walk+dig"`. It lights the grove's five trees and the grass at their feet with the fire tool's element, then walks through the grove for 10 s, recording the same keys. In the level profile it lights the planted tree.
- [ ] **Step 2: Run it on the M1:** `godot --path . -s benchmarks/bench_render.gd`.
  - Expected: `procedural play fire` `frame_p99_ms` ≤ 16.7.
  - If it misses, profile the four main-thread costs (texture upload, `apply_cells` batch, remesh churn, collision queue) and fix the largest. The usual levers are: lower the transition apply rate, shrink the texture, or skip uploads of unchanged snapshots.
  - Record the result row in `benchmarks/README.md`.
- [ ] **Step 3: Document the chemistry section in the addon README:**
  - what runs where
  - material properties
  - elements API and fragments API
  - adding a state: a new file in `src/core/chemistry/rules/` with `DKV_CHEM_FIELD`/`DKV_CHEM_RULE`, ordered by its numeric prefix, with the registry generated by SConscript
  - the BotW evidence table (decompilation fields → what this engine took)
- [ ] **Step 4: Run the full suite:** `cd addons/dk_voxel && ./build.sh --test && cd ../.. && godot --headless --path . -s tests/run_tests.gd`, then check `ALL GODOT TESTS PASSED` and that selftest has no FAIL lines.
- [ ] **Step 5: Commit** — `git commit -m "perf(chem): fire benchmark phase; docs"`
