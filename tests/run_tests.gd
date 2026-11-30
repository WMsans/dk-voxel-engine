extends SceneTree
## Engine-level checks: godot --headless --path . -s tests/run_tests.gd
## A ball must rest on meshed terrain, fall when the ground under it is dug, and stop on the new floor.
## Endless worlds must stream: load around a viewer, unload what it leaves behind, keep edits.

var failed := 0


func check(ok: bool, what: String) -> void:
	print("  %s  %s" % ["ok  " if ok else "FAIL", what])
	if not ok:
		failed += 1


func settle(frames: int) -> void:
	for i in frames:
		await physics_frame


## Deletes a save directory and everything under it (DirAccess has no recursive remove).
func rm_dir(path: String) -> void:
	var abs := ProjectSettings.globalize_path(path)
	if not DirAccess.dir_exists_absolute(abs):
		return
	var d := DirAccess.open(path)
	if d == null:
		return
	d.list_dir_begin()
	var f := d.get_next()
	while f != "":
		if f != "." and f != "..":
			if d.current_is_dir():
				rm_dir(path.path_join(f))
			else:
				DirAccess.remove_absolute(path.path_join(f))
		f = d.get_next()
	d.list_dir_end()
	DirAccess.remove_absolute(abs)


## Waits until every chunk under `aabb` (global) is loaded and meshed at its wanted LOD; with
## `need_collision`, also until every chunk with a surface has a body. The generation workers run niced, so a busy
## host slows them without slowing the frame count: this measures progress, not time. It gives up only when the
## pending count has not dropped for `stall` seconds, which is what a hang looks like.
func await_ready(w: VoxelWorld, aabb: AABB, need_collision := true, stall := 30.0) -> bool:
	var last := w.get_pending_count()
	var until := Time.get_ticks_msec() + int(stall * 1000.0)
	while Time.get_ticks_msec() < until:
		if w.is_area_ready(aabb, need_collision):
			return true
		await process_frame
		var n := w.get_pending_count()
		if n < last:
			last = n
			until = Time.get_ticks_msec() + int(stall * 1000.0)
	return w.is_area_ready(aabb, need_collision)


## A material set whose entry `id` is wood with the core selftest's values (ignites at 250 C, burns 3 s at
## 700 C, spreads at 1, burns away) and every other id left inert.
func wood_set(id: int) -> VoxelMaterialSet:
	var defs: Array[VoxelMaterialDef] = []
	for i in id + 1:
		var d := VoxelMaterialDef.new()
		if i == id:
			d.chem_ignition_temperature = 250.0
			d.chem_burn_duration = 3.0
			d.chem_burn_temperature = 700.0
			d.chem_fire_spread = 1.0
			d.chem_thermal_conductivity = 0.5
			# chem_burnt_material stays -1 = removed, so burnt wood leaves a hole.
		defs.append(d)
	var set := VoxelMaterialSet.new()
	set.materials = defs
	return set


## Wood id 1 and grass id 2: the core selftest's burning materials, both thermal.
func fire_set() -> VoxelMaterialSet:
	var defs: Array[VoxelMaterialDef] = []
	for i in 3:
		var d := VoxelMaterialDef.new()
		if i == 1:
			d.chem_ignition_temperature = 250.0
			d.chem_burn_duration = 3.0
			d.chem_burn_temperature = 700.0
			d.chem_fire_spread = 1.0
			d.chem_thermal_conductivity = 0.5
		elif i == 2:
			d.chem_ignition_temperature = 200.0
			d.chem_burn_duration = 1.5
			d.chem_burn_temperature = 500.0
			d.chem_fire_spread = 0.9
			d.chem_thermal_conductivity = 0.5
		defs.append(d)
	var set := VoxelMaterialSet.new()
	set.materials = defs
	return set


## Wood and grass that burn for 10 s and 5 s: the two-viewer and moved-world checks need the fires to overlap.
func slow_fire_set() -> VoxelMaterialSet:
	var defs: Array[VoxelMaterialDef] = []
	for i in 3:
		var d := VoxelMaterialDef.new()
		if i == 1:
			d.chem_ignition_temperature = 250.0
			d.chem_burn_duration = 10.0
			d.chem_burn_temperature = 700.0
			d.chem_fire_spread = 1.0
			d.chem_thermal_conductivity = 0.5
		elif i == 2:
			d.chem_ignition_temperature = 200.0
			d.chem_burn_duration = 5.0
			d.chem_burn_temperature = 500.0
			d.chem_fire_spread = 0.9
			d.chem_thermal_conductivity = 0.5
		defs.append(d)
	var set := VoxelMaterialSet.new()
	set.materials = defs
	return set


## Wood that burns for 2 s: the late-torn check needs a known remaining burn.
func short_fire_set() -> VoxelMaterialSet:
	var defs: Array[VoxelMaterialDef] = []
	for i in 2:
		var d := VoxelMaterialDef.new()
		if i == 1:
			d.chem_ignition_temperature = 250.0
			d.chem_burn_duration = 1.5
			d.chem_burn_temperature = 700.0
			d.chem_fire_spread = 1.0
			d.chem_thermal_conductivity = 0.5
		defs.append(d)
	var set := VoxelMaterialSet.new()
	set.materials = defs
	return set


## Ice (id 1) that melts into the one liquid (id 9) at 0 C: a chemistry batch that removes cells without fire.
func melt_set() -> VoxelMaterialSet:
	var defs: Array[VoxelMaterialDef] = []
	for i in 10:
		var d := VoxelMaterialDef.new()
		if i == 1:
			d.chem_rest_temperature_enabled = true
			d.chem_rest_temperature = -10.0
			d.chem_melt_temperature_enabled = true
			d.chem_melt_temperature = 0.0
			d.chem_melted_material = 9
			d.chem_thermal_conductivity = 1.0
		elif i == 9:
			d.liquid = true
		defs.append(d)
	var set := VoxelMaterialSet.new()
	set.materials = defs
	return set


## Vertices the drawn mesh has, 0 when it has no surface left (an emptied fragment).
func surface_vertices(m: Mesh) -> int:
	var am := m as ArrayMesh
	if am == null or am.get_surface_count() == 0:
		return 0
	return (am.surface_get_arrays(0)[Mesh.ARRAY_VERTEX] as PackedVector3Array).size()


## Chemistry ticks on its own thread in real time, so a wait for it is in seconds, not frames: headless runs
## _process far faster than the 60 fps the brief's frame budgets assume.
func await_seconds(seconds: float) -> void:
	var until := Time.get_ticks_msec() + int(seconds * 1000.0)
	while Time.get_ticks_msec() < until:
		await process_frame


## Waits until `f` is true, for at most `seconds` of real time. Returns the last answer.
func await_chem(seconds: float, f: Callable) -> bool:
	var until := Time.get_ticks_msec() + int(seconds * 1000.0)
	while Time.get_ticks_msec() < until:
		if f.call():
			return true
		await process_frame
	return f.call()


## Waits until the world has applied everything it queued, so stats describe a settled world: three quiet frames
## in a row. Progress, not time, for the reason in await_ready().
func await_idle(w: VoxelWorld, stall := 30.0) -> bool:
	var quiet := 0
	var last := w.get_pending_count()
	var until := Time.get_ticks_msec() + int(stall * 1000.0)
	while Time.get_ticks_msec() < until:
		await process_frame
		var n := w.get_pending_count()
		if n == 0:
			quiet += 1
			if quiet >= 3:
				return true
		else:
			quiet = 0
		if n < last:
			last = n
			until = Time.get_ticks_msec() + int(stall * 1000.0)
	return false


## A set of `n` plain defs where each id in `liquids` is liquid.
func liquid_set(n: int, liquids: Array) -> VoxelMaterialSet:
	var defs: Array[VoxelMaterialDef] = []
	for i in n:
		var d := VoxelMaterialDef.new()
		d.liquid = i in liquids
		defs.append(d)
	var set := VoxelMaterialSet.new()
	set.materials = defs
	return set


## Water Task 5: the liquid flag, water instances, the liquid queries, the camera uniforms and a save round trip.
## What a material weighs, how it breaks and how it goes off (the city set's concrete, glass and fuel).
func physical_checks() -> void:
	var w := VoxelWorld.new()
	w.cell_size = 0.5
	w.bounds_size = Vector3i(8, 4, 8)
	w.material_set = load("res://demo/city_materials.tres")
	root.add_child(w)
	var v := VoxelViewer.new()
	v.position = Vector3(32, 10, 32)
	v.chemistry_distance = 60.0
	v.view_distance = 100.0
	root.add_child(v)
	await await_idle(w)
	w.build_box(Transform3D(Basis(), Vector3(32, 4, 32)), Vector3(28, 3, 28), 1, true) # concrete, top at 7
	w.build_box(Transform3D(Basis(), Vector3(12, 9, 12)), Vector3(2, 2, 0.5), 4, true) # a glass pane
	w.build_box(Transform3D(Basis(), Vector3(12, 9, 24)), Vector3(2, 1, 2), 4, true)
	w.build_box(Transform3D(Basis(), Vector3(12, 8, 40)), Vector3(2, 1, 2), 3, true)
	for x in [36, 40]:
		w.build_box(Transform3D(Basis(), Vector3(x, 8, 40)), Vector3(0.75, 1, 0.75), 6, true) # fuel
	await await_idle(w)
	var broken := []
	var booms := []
	w.shattered.connect(func(at: Vector3, m: int, vol: float, f: VoxelFragment) -> void: broken.append([at, m, vol, f]))
	w.exploded.connect(func(at: Vector3, r: float, _res: Dictionary) -> void: booms.append([at, r]))

	check(not w.impact(Vector3(12, 9, 12.5), 30.0).changed and broken.is_empty(), "physical: a tap does not break glass")
	check(not w.impact(Vector3(20, 7, 20), 1e9).changed, "physical: no blow shatters concrete")
	var r := w.impact(Vector3(12, 9, 12.5), 100.0)
	check(r.changed and r.volume > 4.0 and broken.size() == 1 and broken[0][1] == 4 and broken[0][3] == null, "physical: a blow breaks the pane (%.1f m3)" % r.volume)
	check(w.get_density(Vector3(12, 6.5, 12)) > 0.9, "physical: and not the concrete it stands on")

	var steel := w.tear_box(Transform3D(Basis(), Vector3(12, 8, 40)), Vector3(2, 1, 2), 9)
	var weighs := 0.0
	var slide := 0.0
	for id: int in steel.get_materials(): # the foot shares a layer with the concrete it stood on
		weighs += steel.get_materials()[id] * w.material_set.materials[id].density
		slide += steel.get_materials()[id] * w.material_set.materials[id].friction
	slide /= steel.get_volume()
	check(absf(steel.get_mass() / weighs - 1.0) < 0.001 and steel.get_mass() > 7000.0 * steel.get_volume(), "physical: steel weighs its volume (%.0f kg)" % steel.get_mass())
	check(absf(steel.get_friction() - slide) < 0.001, "physical: and slides like what it is made of (%.2f)" % steel.get_friction())
	var body := RigidBody3D.new()
	body.freeze = true
	body.position = steel.get_center()
	root.add_child(body)
	w.track_fragment(steel, body)
	steel.update_body(body, true)
	check(is_equal_approx(body.mass, steel.get_mass()) and is_equal_approx(body.physics_material_override.friction, steel.get_friction()), "physical: update_body hands it to the body")
	check(steel.get_material(body.position) == 3, "physical: get_material names it")
	check(w.is_fragment_grounded(steel), "physical: torn in place, it still touches the terrain")
	var was := steel.get_mass()
	steel.dig_sphere(body.position, 0.8, 9)
	check(steel.get_mass() < was - 100.0, "physical: a dig makes it lighter at once")
	body.position.y += 3.0
	check(not w.is_fragment_grounded(steel), "physical: lifted, it touches nothing")

	var glass := w.tear_box(Transform3D(Basis(), Vector3(12, 9, 24)), Vector3(1.5, 0.5, 1.5), 9)
	var gb := RigidBody3D.new()
	gb.freeze = true
	gb.position = glass.get_center() + Vector3(0, 6, 0)
	root.add_child(gb)
	w.track_fragment(glass, gb)
	broken.clear()
	check(not glass.impact(gb.position, 5.0).changed and glass.impact(gb.position, 500.0).changed, "physical: a piece of glass breaks under a blow")
	check(broken.size() == 1 and broken[0][3] == glass, "physical: and says which piece")

	w.add_element_sphere(Vector3(36, 8, 40), 1.0, {temperature = 600.0, fire_strength = 1.0}, 0.5)
	check(await await_chem(10.0, func() -> bool: return booms.size() >= 2), "physical: a lit drum goes off and lights the next (%d)" % booms.size())
	check(w.get_density(Vector3(36, 8, 40)) < 0.5 and w.get_density(Vector3(40, 8, 40)) < 0.5, "physical: both are gone")
	for n: Node in [body, gb, v, w]:
		n.free()


func water_checks() -> void:
	var dir := "user://dkv_test_save_water"
	rm_dir(dir)
	var w := VoxelWorld.new()
	w.bounds_size = Vector3i(4, 4, 4)
	w.cell_size = 0.5
	w.save_directory = dir
	w.material_set = liquid_set(12, [9])
	var wmat := ShaderMaterial.new()
	w.water_material = wmat
	var tmat := ShaderMaterial.new()
	w.material = tmat
	root.add_child(w)
	check(w.get_water_id() == 9, "the liquid def's index is the water id")
	var dup := VoxelWorld.new()
	dup.material_set = liquid_set(12, [9, 11]) # a second liquid is reported and ignored
	check(dup.get_water_id() == 9, "a second liquid def is ignored (water id %d)" % dup.get_water_id())
	dup.free()
	var floor_y := 4.0
	w.build_box(Transform3D(Basis(), Vector3(16, 4, 16)), Vector3(14, 4, 14), 3) # slab, top y = 8
	w.dig_box(Transform3D(Basis(), Vector3(16, 7, 16)), Vector3(4, 3, 4), 255) # pit, floor y = 4, walls to 8
	var basin := Vector3(16, 5, 16)
	var want_level := 6.25 # the water box's top: the top water sample (y 6.0) + half a cell
	w.build_box(Transform3D(Basis(), basin), Vector3(3, 1.25, 3), 9)
	var view := VoxelViewer.new()
	view.position = Vector3(16, 12, 16)
	root.add_child(view)
	var cam := Camera3D.new()
	cam.position = Vector3(16, 12, 16)
	root.add_child(cam)
	cam.make_current()
	var area := AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))
	check(await await_ready(w, area), "water area ready")
	check(w.is_in_liquid(basin) and absf(w.get_liquid_level(basin) - want_level) < 1e-3,
		"queries agree with placed water (in %s, level %.3f, want %.2f)" % [w.is_in_liquid(basin), w.get_liquid_level(basin), want_level])
	check(not w.is_in_liquid(Vector3(16, 10, 16)) and is_nan(w.get_liquid_level(Vector3(16, 10, 16))), "dry air is not liquid")
	# a ball dropped into the water falls through to the floor
	var ball := RigidBody3D.new()
	var cs := CollisionShape3D.new()
	cs.shape = SphereShape3D.new() # radius 0.5
	ball.add_child(cs)
	ball.position = Vector3(16, 9, 16)
	root.add_child(ball)
	await settle(200)
	check(absf(ball.position.y - (floor_y + 0.5)) < 0.05, "ball rests on the floor under the water (y = %.3f)" % ball.position.y)
	ball.free()
	var above := Vector3(16.3, 12, 16.1)
	var hit := w.raycast(above, Vector3.DOWN, 30.0, true)
	check(not hit.is_empty() and hit.material == 9, "hit_liquid raycast: %s" % hit)
	check(w.raycast(above, Vector3.DOWN, 30.0).position.y < floor_y + 0.05, "default raycast ignores water")
	var st := w.get_stats()
	check(st.water_instances > 0 and st.water_triangles > 0, "water instances exist (%d, %d triangles)" % [st.water_instances, st.water_triangles])
	# is_water_in_view gates the scene-colour copy: true looking down at the basin, false looking up, away from it
	cam.look_at(Vector3(16, 0, 16.01))
	var down := w.is_water_in_view()
	cam.look_at(Vector3(16, 30, 16.01))
	check(down and not w.is_water_in_view(), "water in view looking down at it (%s), not looking up" % down)
	cam.rotation = Vector3.ZERO
	# water_camera_in follows the active camera, pushed to the water material only (the terrain has no water code)
	if DisplayServer.get_name() == "headless":
		print("  skip  water camera uniforms (headless renderer stores no params; run without --headless)")
	else:
		await process_frame
		var rs := RenderingServer
		check(rs.material_get_param(wmat.get_rid(), "water_camera_in") == false, "camera in air: water_camera_in false")
		cam.position = Vector3(16, 5, 16)
		await process_frame
		await process_frame
		check(rs.material_get_param(wmat.get_rid(), "water_camera_in") == true, "camera in water: water_camera_in true")
		check(rs.material_get_param(tmat.get_rid(), "water_camera_in") == null, "nothing pushed to the terrain material")
	# Task 9: VoxelUnderwater switches the WorldEnvironment's fog and the effect while the camera is in water
	var we := WorldEnvironment.new()
	var env := Environment.new()
	env.fog_enabled = true
	env.fog_light_color = Color(0.7, 0.8, 0.92)
	env.fog_density = 0.0004
	env.fog_aerial_perspective = 0.6
	env.fog_sky_affect = 0.0
	env.fog_light_energy = 0.7 # off the under-water values, so the restore check sees them come back
	env.fog_sun_scatter = 0.3
	env.fog_height_density = 0.05
	we.environment = env
	root.add_child(we)
	var uw := VoxelUnderwater.new()
	uw.world = w
	uw.effect = VoxelUnderwaterEffect.new()
	root.add_child(uw)
	var level := want_level
	var flips := [0]
	uw.underwater_changed.connect(func(_on: bool) -> void: flips[0] += 1)
	var fog := func() -> Array: return VoxelUnderwater.FOG_FIELDS.map(func(f: StringName) -> Variant: return env.get(f))
	var env_before: Array = fog.call()
	wmat.shader = VoxelUnderwater.SHADER
	for i in 7: # bob across the surface, ending above it
		cam.position.y = level + (0.6 if i % 2 == 0 else -0.6)
		await process_frame
		await process_frame
		check(uw.is_underwater == (i % 2 == 1), "underwater state at bob %d" % i)
		check(uw.effect.enabled == uw.is_underwater and (env.fog_mode == Environment.FOG_MODE_DEPTH) == uw.is_underwater
				and env.fog_sky_affect == (1.0 if uw.is_underwater else 0.0)
				and is_equal_approx(env.fog_light_energy, 1.0 if uw.is_underwater else 0.7)
				and is_equal_approx(env.fog_sun_scatter, 0.0 if uw.is_underwater else 0.3)
				and is_equal_approx(env.fog_height_density, 0.0 if uw.is_underwater else 0.05)
				and (not uw.is_underwater or is_equal_approx(uw.effect.water_level, level)), "effect, its level and water fog follow the state at bob %d" % i)
		check(wmat.shader == (VoxelUnderwater.SHADER_UNDER if uw.is_underwater else VoxelUnderwater.SHADER), "unshaded water shader only while under water, bob %d" % i)
	check(flips[0] == 6, "underwater_changed once per crossing (%d)" % flips[0])
	check(fog.call() == env_before, "fog restored exactly after leaving the water (all %d fields)" % env_before.size())
	# the water material replaced while under water: the old one gets its shader back, the new one is swapped
	wmat.set_shader_parameter(&"ssr_steps", 7)
	cam.position.y = level - 0.6
	await process_frame
	await process_frame
	var wmat2 := ShaderMaterial.new()
	wmat2.shader = VoxelUnderwater.SHADER
	w.water_material = wmat2
	await process_frame
	await process_frame
	check(wmat.shader == VoxelUnderwater.SHADER and wmat2.shader == VoxelUnderwater.SHADER_UNDER,
			"water material replaced under water: the old one is restored, the new one swapped")
	cam.position.y = level + 0.6
	await process_frame
	await process_frame
	check(not uw.is_underwater and wmat.shader == VoxelUnderwater.SHADER and wmat2.shader == VoxelUnderwater.SHADER
			and wmat.get_shader_parameter(&"ssr_steps") == 7, "after surfacing both materials are lit, parameters kept")
	w.water_material = wmat
	# stopping the node (process_mode disabled) under water leaves the water: fog and shader restored
	cam.position.y = level - 0.6
	await process_frame
	await process_frame
	uw.process_mode = Node.PROCESS_MODE_DISABLED
	check(not uw.is_underwater and fog.call() == env_before and wmat.shader == VoxelUnderwater.SHADER, "disabling the node under water leaves the water")
	uw.process_mode = Node.PROCESS_MODE_INHERIT
	cam.position.y = level - 0.6
	await process_frame
	await process_frame
	check(uw.is_underwater and fog.call() != env_before, "under water again before removing the node")
	root.remove_child(uw)
	check(fog.call() == env_before and not uw.effect.enabled and wmat.shader == VoxelUnderwater.SHADER,
			"removing the node under water restores the fog and the water shader and disables the effect")
	wmat.shader = null
	uw.free()
	we.free()
	# save directory round trip: reset() writes the edited chunks and rebuilds from them
	w.reset()
	check(w.is_in_liquid(basin), "water survives a save round trip")
	check(await await_ready(w, area), "reloaded water area ready")
	check(w.get_stats().water_instances > 0, "reloaded water is drawn")
	cam.look_at(Vector3(16, 0, 16.01))
	check(w.is_water_in_view(), "reloaded water in view looking down at it")
	# a set with no liquid: water id -1, water instances gone after the remesh
	w.material_set = liquid_set(12, [])
	check(w.get_water_id() == -1 and not w.is_in_liquid(basin), "no liquid in the set: water id -1, no water")
	await await_idle(w)
	check(await await_ready(w, area) and w.get_stats().water_instances == 0, "water instances gone (%d)" % w.get_stats().water_instances)
	check(not w.is_water_in_view(), "no water in view once its instances are gone, looking down at the basin")
	w.free()
	view.free()
	cam.free()
	rm_dir(dir)


## Chemistry Task 9: the demo's materials.tres content, its four element tools, and the grab's fragment
## tracking (a torn chunk burns out and is dropped; a fused one is untracked).
func demo_checks() -> void:
	# --- main.tscn's light: PBR as shipped (the roughness maps need specular), the cel rig only for CelEffect ---
	var main_scene: Node = load("res://demo/main.tscn").instantiate()
	var terrain := (main_scene.get_node("World") as VoxelWorld).material as ShaderMaterial
	var sun_light := main_scene.get_node("Sun") as DirectionalLight3D
	var main_env := (main_scene.get_node("WorldEnvironment") as WorldEnvironment).environment
	check(not terrain.shader.code.contains("specular_disabled") and sun_light.light_specular > 0.0
			and main_env.reflected_light_source != Environment.REFLECTION_SOURCE_DISABLED, "demo: without the cel look the terrain has specular")
	var cel: CelEffect = (main_scene.get_node("WorldEnvironment") as WorldEnvironment).compositor.compositor_effects[0]
	cel.light(terrain, sun_light, main_env)
	check(terrain.shader.code.contains("specular_disabled") and sun_light.light_specular == 0.0 and terrain.get_shader_parameter(&"leaf_material") == 18
			and main_env.reflected_light_source != Environment.REFLECTION_SOURCE_DISABLED, "demo: the cel look drops direct specular, keeps reflections")
	cel.reflections = false
	cel.light(terrain, sun_light, main_env)
	check(main_env.reflected_light_source == Environment.REFLECTION_SOURCE_DISABLED, "demo: CelEffect.reflections off drops the reflections too")
	main_scene.free()

	# --- materials.tres ---
	var demo: VoxelMaterialSet = load("res://demo/materials.tres")
	var mats := demo.materials
	check(mats.size() == 23 and mats.size() <= 32, "demo: 23 material ids, inside the shader's 32 slots (%d)" % mats.size())
	if mats.size() < 23:
		return
	var liquids := range(mats.size()).filter(func(i: int) -> bool: return mats[i].liquid)
	check(liquids == [22], "demo: exactly one liquid def, Water at index 22 (%s)" % [liquids])
	var water: VoxelMaterialDef = mats[22]
	check(water.name == "Water" and water.hardness == 0 and water.chem_freeze_temperature_enabled
			and is_equal_approx(water.chem_freeze_temperature, -1.0) and water.chem_frozen_material == 20
			and is_equal_approx(water.chem_thermal_conductivity, mats[20].chem_thermal_conductivity), "demo: water freezes to Ice at -1 C")
	var wood: VoxelMaterialDef = mats[19]
	var ice: VoxelMaterialDef = mats[20]
	var scorched: VoxelMaterialDef = mats[21]
	check(wood.name == "Wood" and ice.name == "Ice" and scorched.name == "Scorched soil", "demo: ids 19-21 are Wood, Ice, Scorched soil")
	check(is_equal_approx(wood.chem_ignition_temperature, 250.0) and is_equal_approx(wood.chem_burn_duration, 3.0)
			and is_equal_approx(wood.chem_burn_temperature, 700.0) and is_equal_approx(wood.chem_fire_spread, 1.0)
			and wood.chem_burnt_material == -1 and is_equal_approx(wood.chem_thermal_conductivity, 0.5)
			and is_equal_approx(wood.chem_electrical_resistivity, 50.0), "demo: wood ignites at 250 and burns away in 3 s at 700")
	var bark: VoxelMaterialDef = mats[17]
	check(is_equal_approx(bark.chem_ignition_temperature, 250.0) and is_equal_approx(bark.chem_burn_duration, 3.0)
			and is_equal_approx(bark.chem_fire_spread, 1.0) and is_equal_approx(bark.chem_thermal_conductivity, 0.5), "demo: bark matches wood")
	var leaf: VoxelMaterialDef = mats[18]
	check(is_equal_approx(leaf.chem_ignition_temperature, 200.0) and is_equal_approx(leaf.chem_burn_duration, 1.0)
			and is_equal_approx(leaf.chem_burn_temperature, 600.0) and leaf.chem_burnt_material == -1, "demo: leaves ignite at 200 and burn away in 1 s")
	var grass: VoxelMaterialDef = mats[1]
	check(is_equal_approx(grass.chem_ignition_temperature, 200.0) and is_equal_approx(grass.chem_burn_duration, 1.5)
			and is_equal_approx(grass.chem_burn_temperature, 500.0) and is_equal_approx(grass.chem_fire_spread, 0.9)
			and grass.chem_burnt_material == 21, "demo: grass burns to scorched soil")
	var slop: VoxelMaterialDef = mats[16]
	check(is_equal_approx(slop.chem_ignition_temperature, 200.0) and is_equal_approx(slop.chem_burn_duration, 1.5)
			and is_equal_approx(slop.chem_fire_spread, 0.9) and slop.chem_burnt_material == 21, "demo: slop grass matches grass")
	var gold: VoxelMaterialDef = mats[5]
	check(is_equal_approx(gold.chem_electrical_resistivity, 0.1) and is_equal_approx(gold.chem_thermal_conductivity, 3.0), "demo: gold conducts heat and charge")
	check(ice.chem_rest_temperature_enabled and is_equal_approx(ice.chem_rest_temperature, -10.0) and ice.chem_melt_temperature_enabled
			and is_equal_approx(ice.chem_melt_temperature, 0.0) and ice.chem_melted_material == 22
			and is_equal_approx(ice.chem_thermal_conductivity, 1.0), "demo: ice rests at -10 C and melts into water (22) at 0")
	check(not scorched.chem_ignition_temperature_enabled and is_equal_approx(scorched.chem_thermal_conductivity, 0.0), "demo: scorched soil is inert")

	# --- the four element tools, against the demo's own material set ---
	var dw := VoxelWorld.new()
	dw.bounds_size = Vector3i(4, 4, 4)
	dw.cell_size = 0.5
	dw.material_set = demo
	var dwroot := Node3D.new()
	root.add_child(dwroot)
	dwroot.add_child(dw)
	dw.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 1) # grass ground, top y = 2
	dw.build_box(Transform3D(Basis(), Vector3(16, 4, 16)), Vector3(1.5, 1, 1.5), 19) # wood block, y 3..5
	dw.build_box(Transform3D(Basis(), Vector3(8, 2.5, 8)), Vector3(1, 0.5, 1), 20) # ice block, y 2..3
	dw.build_box(Transform3D(Basis(), Vector3(24, 2.5, 16)), Vector3(1, 0.5, 1), 5) # gold block, y 2..3
	var dview := VoxelViewer.new()
	dview.position = Vector3(16, 10, 16)
	root.add_child(dview)
	check(await await_ready(dw, AABB(Vector3(4, 0, 4), Vector3(24, 12, 24)), false), "demo: the tool-test ground is ready")

	var dcarrier := CharacterBody3D.new()
	dwroot.add_child(dcarrier)
	var dcam := Camera3D.new()
	dcarrier.add_child(dcam)
	var dtools := VoxelTools.new()
	dtools.world = dw
	dtools.camera = dcam
	dcarrier.add_child(dtools)
	dcam.global_position = Vector3(16, 6, 24)
	dcam.look_at(Vector3(16, 4, 16))
	dtools.fire()
	var lit := await await_chem(5.0, func() -> bool: return dw.get_chemistry(Vector3(16, 4, 16)).burning)
	check(lit, "demo: the fire tool lights wood")

	dcam.global_position = Vector3(8, 5, 14)
	dcam.look_at(Vector3(8, 2.5, 8))
	dtools.frost()
	check(await await_chem(3.0, func() -> bool: return dw.get_chemistry(Vector3(8, 2.5, 8)).temperature < 0.0), "demo: the frost tool cools ice below freezing")
	var ice_top: float = dw.raycast(Vector3(8, 8, 8), Vector3.DOWN, 8.0).get("position", Vector3.ZERO).y
	dcam.global_position = Vector3(8.5, 6, 8.5)
	dcam.look_at(Vector3(8, 3, 8))
	dtools.fire()
	check(await await_chem(6.0, func() -> bool:
		return dw.raycast(Vector3(8, 8, 8), Vector3.DOWN, 8.0).get("position", Vector3.ZERO).y < ice_top - 0.4),
		"demo: frost then fire melts the ice away")

	dcam.global_position = Vector3(16, 4, 24)
	dcam.look_at(Vector3(16, 2, 22))
	dtools.splash()
	check(await await_chem(3.0, func() -> bool: return dw.get_chemistry(Vector3(16, 2, 22)).wetness > 0.3), "demo: the splash tool soaks the ground")

	dcam.global_position = Vector3(24, 5, 22)
	dcam.look_at(Vector3(24, 2.5, 16))
	dtools.lightning()
	check(await await_chem(3.0, func() -> bool: return dw.get_chemistry(Vector3(24, 2.5, 16)).charge > 0.1), "demo: the lightning tool charges gold")

	# --- grab: a torn burning fragment is tracked, dies with its body, and is untracked when merged ---
	var gw := VoxelWorld.new()
	gw.bounds_size = Vector3i(4, 4, 4)
	gw.cell_size = 0.5
	gw.material_set = fire_set()
	var gwroot := Node3D.new()
	root.add_child(gwroot)
	gwroot.add_child(gw)
	gw.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3) # stone ground
	gw.build_box(Transform3D(Basis(), Vector3(16, 5, 16)), Vector3(3, 2, 0.5), 1) # wooden wall, 1 m thick
	var gview := VoxelViewer.new()
	gview.position = Vector3(16, 10, 16)
	root.add_child(gview)
	check(await await_ready(gw, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16)), false), "demo: the grab-test wall is ready")
	gw.add_element_sphere(Vector3(15, 5, 16), 2.0, {"temperature": 600.0, "fire_strength": 1.0}, 5.0)
	check(await await_chem(10.0, func() -> bool: return gw.get_chemistry(Vector3(15, 5, 16)).burning), "demo: the grab-test wall caught fire")
	var gcarrier := CharacterBody3D.new()
	gwroot.add_child(gcarrier)
	gcarrier.global_position = Vector3(15, 2, 22)
	var gcam := Camera3D.new()
	gcarrier.add_child(gcam)
	gcam.global_position = Vector3(15, 5, 22)
	var gtools := VoxelTools.new()
	gtools.world = gw
	gtools.camera = gcam
	gcarrier.add_child(gtools)
	var ggrab := VoxelGrab.new()
	ggrab.world = gw
	ggrab.tools = gtools
	ggrab.camera = gcam
	gcarrier.add_child(ggrab)
	gcam.look_at(Vector3(15, 5, 16))
	check(ggrab.grab() and ggrab.is_holding(), "demo: the grab tool tears off a chunk")
	var burning_chunk := ggrab._held != null and ggrab._held.fragment.is_burning()
	check(burning_chunk, "demo: the grabbed chunk is burning")
	var gone: Array = []
	gw.fragment_burned_out.connect(func(f: VoxelFragment) -> void: gone.append(f))
	if burning_chunk:
		var body: RigidBody3D = ggrab._held.body
		check(await await_chem(9.0, func() -> bool: return not ggrab.is_holding()), "demo: a held chunk that burns out is dropped")
		check(not is_instance_valid(body), "demo: the burned-out chunk's body is freed")
		gone.clear()

	# Fuse a burning chunk into the ground: the merged terrain keeps burning, the piece must be untracked, so no
	# burned-out signal arrives for it later.
	gw.build_box(Transform3D(Basis(), Vector3(16, 5, 18.5)), Vector3(3, 2, 0.5), 1)
	gw.add_element_sphere(Vector3(15, 5, 18.5), 2.0, {"temperature": 600.0, "fire_strength": 1.0}, 5.0)
	check(await await_chem(10.0, func() -> bool: return gw.get_chemistry(Vector3(15, 5, 18.5)).burning), "demo: the fuse-test wall caught fire")
	gcam.global_position = Vector3(15, 5, 22.5)
	gcam.look_at(Vector3(15, 5, 18.5))
	ggrab.grab()
	var fused_ok := ggrab.is_holding()
	var f2: VoxelFragment = ggrab._held.fragment if fused_ok else null
	check(fused_ok and f2 != null and f2.is_burning(), "demo: the chunk to fuse is burning")
	gcam.look_at(Vector3(16, 2, 21))
	check(ggrab.fuse(), "demo: the burning chunk fuses into the ground")
	check(f2 != null and not gw.is_fragment_tracked(f2), "demo: a fused chunk is untracked")
	gone.clear()
	await await_seconds(5.0)
	check(not ggrab.is_holding() and gone.is_empty(), "demo: a fused chunk never burns out late (%d)" % gone.size())

	# The loose-chunk path settles the same way: merging stops the tracking before the body goes.
	gw.build_box(Transform3D(Basis(), Vector3(16, 4, 24)), Vector3(1.5, 1.5, 1.5), 1) # a lump to drop
	var settle_f: VoxelFragment = gw.tear_sphere(Vector3(16, 4, 24), 1.2, gtools.dig_power)
	check(settle_f != null, "demo: the settle-test chunk is torn from the ground")
	if settle_f != null:
		var settle_c := ggrab._spawn(settle_f)
		ggrab._loose.append(settle_c)
		check(gw.is_fragment_tracked(settle_f), "demo: a dropped chunk is tracked")
		ggrab._settle(settle_c)
		check(not gw.is_fragment_tracked(settle_f), "demo: a settled chunk is untracked")

	# --- A loose chunk is terrain to the tools too: the dig tool carves the one it aims at, the bomb carves the
	# ones in its blast, and a chunk the dig cuts in two drops its piece as a new loose chunk ---
	gw.build_box(Transform3D(Basis(), Vector3(13, 4, 8)), Vector3(0.75, 0.75, 0.75), 1)
	gw.build_box(Transform3D(Basis(), Vector3(19, 4, 8)), Vector3(0.75, 0.75, 0.75), 1)
	gw.build_box(Transform3D(Basis(), Vector3(16, 4, 8)), Vector3(3, 0.25, 0.25), 1) # two lumps on a thin neck
	var bar_f: VoxelFragment = gw.tear_box(Transform3D(Basis(), Vector3(16, 4, 8)), Vector3(3.2, 1.0, 1.0), 0)
	check(bar_f != null, "demo: the barred chunk is torn from the ground")
	if bar_f != null:
		var bar_c := ggrab._spawn(bar_f)
		bar_c.body.freeze = true # still, so the pick ray cannot miss it between frames
		bar_c.body.collision_layer = VoxelGrab.PICK_LAYER
		ggrab._loose.append(bar_c)
		check(is_equal_approx(bar_c.body.mass, maxf(bar_f.get_volume() * 8.0, 1.0)),
				"demo: a chunk's mass is its volume (%0.1f kg)" % bar_c.body.mass)
		await settle(2)
		check(ggrab._loose.size() == 1, "demo: one loose chunk before the cut (%d)" % ggrab._loose.size())
		gcam.global_position = Vector3(16, 4, 12)
		gcam.look_at(Vector3(16, 4, 8))
		check(gtools.dig(), "demo: the dig tool cuts the loose chunk it aims at")
		check(await await_chem(5.0, func() -> bool: return ggrab._loose.size() == 2),
				"demo: the cut piece falls as a new loose chunk (%d)" % ggrab._loose.size())
		check(gw.get_fragments_in(AABB(Vector3(11, 0, 4), Vector3(10, 10, 8))).size() == 2, "demo: both halves stay tracked")

	gw.build_box(Transform3D(Basis(), Vector3(22, 4, 8)), Vector3(1.5, 1.5, 1.5), 1)
	var aim_f: VoxelFragment = gw.tear_box(Transform3D(Basis(), Vector3(22, 4, 8)), Vector3(1.5, 1.5, 1.5), 0)
	check(aim_f != null, "demo: the aim-test chunk is torn from the ground")
	if aim_f != null:
		var aim_c := ggrab._spawn(aim_f)
		aim_c.body.freeze = true
		aim_c.body.collision_layer = VoxelGrab.PICK_LAYER
		ggrab._loose.append(aim_c)
		await settle(2)
		gcam.global_position = Vector3(22, 4, 12)
		gcam.look_at(Vector3(22, 4, 8))
		var aim_before := aim_f.get_volume()
		var drawn_before: Mesh = aim_c.mesh.mesh
		var verts_before := surface_vertices(drawn_before)
		check(gtools.dig() and aim_f.get_volume() < aim_before,
				"demo: the dig tool carves the loose chunk it aims at (%.2f -> %.2f)" % [aim_before, aim_f.get_volume()])
		# The remesh lands on a worker: wait for the fragment's own mesh to be replaced, then the drawn mesh must
		# be that one, not the shape the chunk was born with.
		check(await await_chem(5.0, func() -> bool: return aim_f.get_mesh() != drawn_before),
				"demo: the carved chunk remeshes")
		check(aim_c.mesh.mesh == aim_f.get_mesh(),
				"demo: a carved chunk draws its new mesh (%d -> %d vertices)" % [verts_before, surface_vertices(aim_f.get_mesh())])
		check(await await_chem(5.0, func() -> bool: return aim_f.get_collision_boxes().size() > 0),
				"demo: a carved chunk has merged collision boxes")
		check(aim_c.body.get_shape_owners().size() == aim_f.get_collision_boxes().size(),
				"demo: the chunk's body carries those boxes (%d)" % aim_c.body.get_shape_owners().size())
		var bomb := VoxelBomb.new()
		bomb.world = gw
		bomb.fuse = 999.0
		gwroot.add_child(bomb)
		bomb.global_position = aim_c.body.global_position + Vector3.UP * 4.0
		var bomb_before := aim_f.get_volume()
		bomb._explode()
		check(aim_f.get_volume() < bomb_before,
				"demo: the bomb digs the loose chunk in its blast (%.2f -> %.2f)" % [bomb_before, aim_f.get_volume()])
		# Dug to nothing: there is no surface left to draw or collide with, so the body goes too.
		var empty_body: RigidBody3D = aim_c.body
		var empty_res: Dictionary = aim_f.dig_box(Transform3D(Basis(), aim_f.get_center()), Vector3(10, 10, 10), 0, false)
		check(empty_res.get("empty", false), "demo: the chunk is dug to nothing")
		check(await await_chem(5.0, func() -> bool: return not ggrab._loose.has(aim_c)),
				"demo: a chunk dug to nothing leaves the loose list (%d)" % ggrab._loose.size())
		await settle(2)
		check(not is_instance_valid(empty_body), "demo: a chunk dug to nothing frees its body")

	dw.free()
	dwroot.free()
	dview.free()
	gw.free()
	gwroot.free()
	gview.free()


## Chemistry Task 7 (threads): reset() 20 times and free() while 100 burning pieces are tracked.
func thread_reset_checks() -> void:
	var w := VoxelWorld.new()
	w.bounds_size = Vector3i(4, 2, 4)
	w.cell_size = 0.5
	w.material_set = slow_fire_set()
	w.chemistry_rate = 60.0
	root.add_child(w)
	w.build_box(Transform3D(Basis(), Vector3(16, 4, 16)), Vector3(10, 0.5, 10), 1)
	var v := VoxelViewer.new()
	v.position = Vector3(16, 12, 16)
	v.chemistry_distance = 30.0
	root.add_child(v)
	check(await await_ready(w, AABB(Vector3(6, 0, 6), Vector3(20, 8, 20)), false), "threads: reset-test slab ready")

	var pieces: Array[VoxelFragment] = []
	var bodies: Array[Node3D] = []
	for ix in 10:
		for iz in 10:
			var pos := Vector3(7.0 + ix * 2.0, 4.0, 7.0 + iz * 2.0)
			var f: VoxelFragment = w.tear_box(Transform3D(Basis(), pos), Vector3(0.7, 0.5, 0.7), 0)
			if f != null:
				pieces.append(f)
				var b := Node3D.new()
				b.position = pos
				root.add_child(b)
				bodies.append(b)
	check(pieces.size() == 100, "threads: tore 100 pieces (%d)" % pieces.size())

	var quiet := [false]
	var post_reset_signals := [0]
	w.fragment_burned_out.connect(func(_f: VoxelFragment) -> void:
		if quiet[0]:
			post_reset_signals[0] += 1)
	w.fragment_changed.connect(func(_f: VoxelFragment, _r: Dictionary) -> void:
		if quiet[0]:
			post_reset_signals[0] += 1)
	w.fragment_split.connect(func(_f: VoxelFragment, _ps: Array) -> void:
		if quiet[0]:
			post_reset_signals[0] += 1)
	w.terrain_edited.connect(func(_aabb: AABB, result: Dictionary) -> void:
		if quiet[0] and result.get("chemistry", false):
			post_reset_signals[0] += 1)

	var track_and_burn := func() -> bool:
		for i in pieces.size():
			w.track_fragment(pieces[i], bodies[i])
		w.add_element_box(Transform3D(Basis(), Vector3(16, 4, 16)), Vector3(12, 2, 12),
			{"temperature": 600.0, "fire_strength": 1.0}, 10.0, 20.0)
		return await await_chem(5.0, func() -> bool:
			for p in pieces:
				if not p.is_burning():
					return false
			return true)

	var all_burned := true
	for r in 20:
		if not await track_and_burn.call():
			all_burned = false
		await settle(2)
		quiet[0] = true
		w.reset()
		await settle(2)
		quiet[0] = false
	check(all_burned, "threads: all 100 pieces burned before each of the 20 resets")

	check(await track_and_burn.call(), "threads: all 100 pieces burned before free")
	await settle(2)
	quiet[0] = true
	w.free()
	await settle(10)
	check(post_reset_signals[0] == 0, "threads: no signal after reset or free (%d)" % post_reset_signals[0])

	v.free()
	for b in bodies:
		b.free()


## Live fragments Task 5: per-cell chemistry in tracked fragments, co-op queries and flood_height.
func fragment_chem_checks() -> void:
	# A wooden fragment lit at one end loses volume, announces chemistry edits, then burns out once.
	var w1 := VoxelWorld.new()
	w1.bounds_size = Vector3i(4, 4, 4)
	w1.cell_size = 0.5
	w1.material_set = wood_set(1)
	root.add_child(w1)
	w1.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3) # ground, top y = 2
	w1.build_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(1, 1, 1), 1) # wooden block
	var v1 := VoxelViewer.new()
	v1.position = Vector3(16, 8, 16)
	root.add_child(v1)
	check(await await_ready(w1, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "fragchem: the block is ready")
	w1.add_element_sphere(Vector3(15, 3, 16), 1.0, {"temperature": 600.0, "fire_strength": 1.0}, 5.0)
	check(await await_chem(8.0, func() -> bool: return w1.get_chemistry(Vector3(15, 3, 16)).burning), "fragchem: the block end caught fire")
	var f1: VoxelFragment = w1.tear_box(Transform3D(Basis(), Vector3(15.5, 3, 16)), Vector3(0.9, 0.9, 0.9), 0)
	check(f1 != null and f1.is_burning(), "fragchem: the torn piece is burning")
	if f1 != null:
		var b1 := Node3D.new()
		b1.position = f1.get_center()
		root.add_child(b1)
		var start1 := f1.get_volume()
		var chem1 := [0]
		var all1 := [0]
		var gone1: Array = []
		w1.fragment_changed.connect(func(_f: VoxelFragment, r: Dictionary) -> void:
			all1[0] += 1
			if r.get("chemistry", false): chem1[0] += 1)
		w1.fragment_burned_out.connect(func(f: VoxelFragment) -> void: gone1.append(f))
		w1.track_fragment(f1, b1)
		var lost1 := await await_chem(12.0, func() -> bool: return f1.get_volume() < start1 - 0.2)
		check(lost1, "fragchem: the burning piece loses volume (%.2f of %.2f)" % [f1.get_volume(), start1])
		check(await await_chem(5.0, func() -> bool: return all1[0] > 0), "fragchem: fragment_changed fires for the chemistry remesh")
		check(chem1[0] > 0, "fragchem: fragment_changed carries chemistry = true (%d of %d)" % [chem1[0], all1[0]])
		var out1 := await await_chem(8.0, func() -> bool: return not gone1.is_empty())
		check(out1 and gone1.size() == 1 and gone1[0] == f1, "fragchem: fragment_burned_out fires once at the end (%d)" % gone1.size())
		b1.queue_free()
	w1.free()
	v1.free()

	# Burning through the middle splits the fragment, and the piece is still burning once tracked.
	var w2 := VoxelWorld.new()
	w2.bounds_size = Vector3i(4, 4, 4)
	w2.cell_size = 0.5
	w2.material_set = wood_set(1)
	root.add_child(w2)
	w2.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3)
	w2.build_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(3, 1, 0.5), 1)
	var v2 := VoxelViewer.new()
	v2.position = Vector3(16, 8, 16)
	root.add_child(v2)
	check(await await_ready(w2, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "fragchem: the wall is ready")
	var f2: VoxelFragment = w2.tear_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(3, 1, 0.5), 0)
	check(f2 != null, "fragchem: the wall slab was torn")
	if f2 != null:
		var b2 := Node3D.new()
		b2.position = f2.get_center()
		root.add_child(b2)
		var pieces2: Array = []
		w2.fragment_split.connect(func(_f: VoxelFragment, ps: Array) -> void: pieces2.append_array(ps))
		w2.track_fragment(f2, b2)
		w2.add_element_sphere(Vector3(16, 3, 16), 1.0, {"temperature": 600.0, "fire_strength": 1.0}, 8.0)
		check(await await_chem(8.0, func() -> bool: return f2.is_burning() and f2.get_chemistry(Vector3(17.25, 3.0, 16.0)).burning), "fragchem: the middle of the slab caught fire")
		f2.dig_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(0.25, 2.0, 1.0), 0, false)
		var split2 := await await_chem(8.0, func() -> bool: return not pieces2.is_empty())
		check(split2, "fragchem: burning through the middle fires fragment_split (%d)" % pieces2.size())
		var burning2 := false
		for p in pieces2:
			var piece: VoxelFragment = p
			var bp := Node3D.new()
			bp.position = piece.get_center()
			root.add_child(bp)
			w2.track_fragment(piece, bp)
			if piece.is_burning():
				burning2 = true
			bp.queue_free()
		check(burning2, "fragchem: a split piece is still burning once tracked")
		b2.queue_free()
	w2.free()
	v2.free()

	# A piece torn 1 s before burn-out is out within 1.5 s: it keeps the remaining burn, not a fresh one.
	var w3 := VoxelWorld.new()
	w3.bounds_size = Vector3i(4, 4, 4)
	w3.cell_size = 0.5
	w3.material_set = short_fire_set()
	root.add_child(w3)
	w3.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3)
	w3.build_box(Transform3D(Basis(), Vector3(16, 5, 16)), Vector3(2, 2, 0.5), 1)
	var v3 := VoxelViewer.new()
	v3.position = Vector3(16, 10, 16)
	root.add_child(v3)
	check(await await_ready(w3, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "fragchem: the burn-out wall is ready")
	w3.add_element_sphere(Vector3(16, 5, 16), 2.0, {"temperature": 600.0, "fire_strength": 1.0}, 5.0)
	check(await await_chem(8.0, func() -> bool: return w3.get_chemistry(Vector3(16, 5, 16)).burning), "fragchem: the wall caught fire")
	await await_seconds(0.5) # about 1 s of the 1.5 s burn left
	var f3: VoxelFragment = w3.tear_sphere(Vector3(16, 5, 16), 1.2, 0)
	check(f3 != null and f3.is_burning(), "fragchem: the late-torn piece is still burning")
	if f3 != null:
		var b3 := Node3D.new()
		b3.position = f3.get_center()
		root.add_child(b3)
		var gone3: Array = []
		w3.fragment_burned_out.connect(func(f: VoxelFragment) -> void: gone3.append(f))
		w3.track_fragment(f3, b3)
		var out3 := await await_chem(1.5, func() -> bool: return not gone3.is_empty())
		check(out3, "fragchem: the late-torn piece burns out within 1.5 s")
		b3.queue_free()
	w3.free()
	v3.free()

	# Untrack then track on another node resumes the fire where it was.
	var w4 := VoxelWorld.new()
	w4.bounds_size = Vector3i(4, 4, 4)
	w4.cell_size = 0.5
	w4.material_set = fire_set()
	root.add_child(w4)
	w4.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3)
	w4.build_box(Transform3D(Basis(), Vector3(16, 5, 16)), Vector3(2, 2, 0.5), 1)
	var v4 := VoxelViewer.new()
	v4.position = Vector3(16, 10, 16)
	root.add_child(v4)
	check(await await_ready(w4, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "fragchem: the re-track wall is ready")
	w4.add_element_sphere(Vector3(16, 5, 16), 2.0, {"temperature": 600.0, "fire_strength": 1.0}, 5.0)
	check(await await_chem(8.0, func() -> bool: return w4.get_chemistry(Vector3(16, 5, 16)).burning), "fragchem: the re-track wall caught fire")
	var f4: VoxelFragment = w4.tear_sphere(Vector3(16, 5, 16), 1.2, 0)
	if f4 != null:
		var b4a := Node3D.new()
		b4a.position = f4.get_center()
		root.add_child(b4a)
		w4.track_fragment(f4, b4a)
		await await_seconds(0.4)
		var before4 := f4.get_volume()
		w4.untrack_fragment(f4)
		var b4b := Node3D.new()
		b4b.position = f4.get_center() + Vector3(0.5, 0, 0)
		root.add_child(b4b)
		w4.track_fragment(f4, b4b)
		check(f4.is_burning(), "fragchem: the re-tracked piece is still burning")
		check(f4.get_volume() <= before4 + 0.01, "fragchem: re-tracking did not restart the burn (%.2f -> %.2f)" % [before4, f4.get_volume()])
		var gone4: Array = []
		w4.fragment_burned_out.connect(func(f: VoxelFragment) -> void: gone4.append(f))
		check(await await_chem(6.0, func() -> bool: return not gone4.is_empty()), "fragchem: the re-tracked piece burns out")
		b4a.queue_free()
		b4b.queue_free()
	w4.free()
	v4.free()

	# Two viewers 200 m apart: the queries and a torn fragment's state are right at both fires.
	var w5 := VoxelWorld.new()
	w5.bounds_size = Vector3i(104, 2, 4)
	w5.cell_size = 2.0
	w5.material_set = slow_fire_set()
	root.add_child(w5)
	for x in [4.0, 204.0]:
		w5.build_box(Transform3D(Basis(), Vector3(x, 1, 16)), Vector3(4, 1, 4), 3) # ground, top y = 2
		w5.build_box(Transform3D(Basis(), Vector3(x, 3.5, 16)), Vector3(1.5, 1.5, 1.5), 1) # wood block
	var v5a := VoxelViewer.new()
	v5a.position = Vector3(4, 9, 16)
	root.add_child(v5a)
	var v5b := VoxelViewer.new()
	v5b.position = Vector3(204, 9, 16)
	root.add_child(v5b)
	check(await await_ready(w5, AABB(Vector3(0, 0, 8), Vector3(208, 12, 24)), false, 60.0), "fragchem: the two-fire area is ready")
	w5.add_element_sphere(Vector3(4, 3.5, 16), 2.0, {"temperature": 600.0, "fire_strength": 1.0, "burn": 10.0}, 20.0)
	w5.add_element_sphere(Vector3(204, 3.5, 16), 2.0, {"temperature": 600.0, "fire_strength": 1.0, "burn": 10.0}, 20.0)
	var both5 := await await_chem(10.0, func() -> bool:
		return w5.get_chemistry(Vector3(4, 3.5, 16)).burning and w5.get_chemistry(Vector3(204, 3.5, 16)).burning)
	check(both5, "fragchem: both fires burn 200 m apart")
	check(w5.get_burning_points(AABB(Vector3(0, 0, 8), Vector3(8, 12, 16)), 32).size() > 0, "fragchem: burning points at the first fire")
	check(w5.get_burning_points(AABB(Vector3(200, 0, 8), Vector3(8, 12, 16)), 32).size() > 0, "fragchem: burning points at the second fire")
	var f5: VoxelFragment = w5.tear_sphere(Vector3(4, 3.5, 16), 3.0, 0)
	check(f5 != null and f5.is_burning(), "fragchem: the far-fire fragment is burning")
	if f5 != null:
		var b5 := Node3D.new()
		b5.position = f5.get_center()
		root.add_child(b5)
		w5.track_fragment(f5, b5)
		check(await await_chem(3.0, func() -> bool: return f5.get_temperature() > 250.0), "fragchem: the far-fire fragment carries its heat (%.0f)" % f5.get_temperature())
		b5.queue_free()
	w5.free()
	v5a.free()
	v5b.free()

	# flood_height: a global water plane puts a burning wall out, and NAN disables it.
	var w6 := VoxelWorld.new()
	w6.bounds_size = Vector3i(4, 4, 4)
	w6.cell_size = 0.5
	w6.material_set = fire_set()
	root.add_child(w6)
	w6.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3)
	w6.build_box(Transform3D(Basis(), Vector3(16, 4, 16)), Vector3(2, 1, 0.5), 1)
	var v6 := VoxelViewer.new()
	v6.position = Vector3(16, 10, 16)
	root.add_child(v6)
	check(await await_ready(w6, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "fragchem: the flood wall is ready")
	w6.add_element_sphere(Vector3(16, 4, 16), 2.0, {"temperature": 600.0, "fire_strength": 1.0}, 6.0)
	check(await await_chem(8.0, func() -> bool: return w6.get_chemistry(Vector3(16, 4, 16)).burning), "fragchem: the flood wall caught fire")
	w6.flood_height = 6.0
	check(await await_chem(7.0, func() -> bool: return not w6.get_chemistry(Vector3(16, 4, 16)).burning), "fragchem: flood_height puts the wall out")
	w6.free()
	v6.free()

	# NAN disables the water plane, on a fresh wall: the flooded one keeps its heat and may burn away.
	var w6n := VoxelWorld.new()
	w6n.bounds_size = Vector3i(4, 4, 4)
	w6n.cell_size = 0.5
	w6n.material_set = fire_set()
	w6n.flood_height = NAN
	root.add_child(w6n)
	w6n.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3)
	w6n.build_box(Transform3D(Basis(), Vector3(16, 4, 16)), Vector3(2, 1, 0.5), 1)
	var v6n := VoxelViewer.new()
	v6n.position = Vector3(16, 10, 16)
	root.add_child(v6n)
	check(await await_ready(w6n, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "fragchem: the NAN flood wall is ready")
	w6n.add_element_sphere(Vector3(16, 4, 16), 2.0, {"temperature": 600.0, "fire_strength": 1.0}, 6.0)
	check(await await_chem(8.0, func() -> bool: return w6n.get_chemistry(Vector3(16, 4, 16)).burning), "fragchem: NAN flood_height disables the water plane")
	w6n.free()
	v6n.free()

	# The same on a world moved by (0, 30, 0): flood_height is still a global y.
	var w7 := VoxelWorld.new()
	w7.bounds_size = Vector3i(4, 4, 4)
	w7.cell_size = 0.5
	w7.material_set = fire_set()
	w7.position = Vector3(0, 30, 0)
	root.add_child(w7)
	w7.build_box(Transform3D(Basis(), Vector3(16, 31, 16)), Vector3(14, 1, 14), 3)
	w7.build_box(Transform3D(Basis(), Vector3(16, 34, 16)), Vector3(2, 1, 0.5), 1)
	var v7 := VoxelViewer.new()
	v7.position = Vector3(16, 40, 16)
	root.add_child(v7)
	check(await await_ready(w7, AABB(Vector3(8, 30, 8), Vector3(16, 16, 16))), "fragchem: the moved flood wall is ready")
	w7.add_element_sphere(Vector3(16, 34, 16), 2.0, {"temperature": 600.0, "fire_strength": 1.0}, 20.0)
	check(await await_chem(6.0, func() -> bool: return w7.get_chemistry(Vector3(16, 34, 16)).burning), "fragchem: the moved wall caught fire")
	w7.flood_height = 36.0
	check(await await_chem(8.0, func() -> bool: return not w7.get_chemistry(Vector3(16, 34, 16)).burning), "fragchem: a moved world's flood_height is a global y")
	w7.free()
	v7.free()

	# Freeing a tracked burning node, and reset() inside fragment_burned_out, are quiet.
	var w8 := VoxelWorld.new()
	w8.bounds_size = Vector3i(4, 4, 4)
	w8.cell_size = 0.5
	w8.material_set = fire_set()
	root.add_child(w8)
	w8.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3)
	w8.build_box(Transform3D(Basis(), Vector3(16, 5, 16)), Vector3(2, 2, 0.5), 1)
	var v8 := VoxelViewer.new()
	v8.position = Vector3(16, 10, 16)
	root.add_child(v8)
	check(await await_ready(w8, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "fragchem: the freed-node wall is ready")
	w8.add_element_sphere(Vector3(16, 5, 16), 2.0, {"temperature": 600.0, "fire_strength": 1.0}, 5.0)
	check(await await_chem(8.0, func() -> bool: return w8.get_chemistry(Vector3(16, 5, 16)).burning), "fragchem: the freed-node wall caught fire")
	var f8: VoxelFragment = w8.tear_sphere(Vector3(16, 5, 16), 1.2, 0)
	if f8 != null:
		var b8 := Node3D.new()
		b8.position = f8.get_center()
		root.add_child(b8)
		var gone8: Array = []
		w8.fragment_burned_out.connect(func(_f: VoxelFragment) -> void: gone8.append(true))
		w8.track_fragment(f8, b8)
		b8.queue_free()
		await await_seconds(1.0)
		check(not is_instance_valid(b8) and gone8.is_empty(), "fragchem: a freed burning body is dropped quietly")
	w8.free()
	v8.free()

	var w9 := VoxelWorld.new()
	w9.bounds_size = Vector3i(4, 4, 4)
	w9.cell_size = 0.5
	w9.material_set = fire_set()
	root.add_child(w9)
	w9.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3)
	w9.build_box(Transform3D(Basis(), Vector3(16, 5, 16)), Vector3(2, 2, 0.5), 1)
	var v9 := VoxelViewer.new()
	v9.position = Vector3(16, 10, 16)
	root.add_child(v9)
	check(await await_ready(w9, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "fragchem: the reset-handler wall is ready")
	w9.add_element_sphere(Vector3(16, 5, 16), 2.0, {"temperature": 600.0, "fire_strength": 1.0}, 5.0)
	check(await await_chem(8.0, func() -> bool: return w9.get_chemistry(Vector3(16, 5, 16)).burning), "fragchem: the reset-handler wall caught fire")
	var f9: VoxelFragment = w9.tear_sphere(Vector3(16, 5, 16), 1.2, 0)
	if f9 != null:
		var b9 := Node3D.new()
		b9.position = f9.get_center()
		root.add_child(b9)
		var resets9 := [0]
		w9.fragment_burned_out.connect(func(_f: VoxelFragment) -> void:
			resets9[0] += 1
			w9.reset())
		w9.track_fragment(f9, b9)
		check(await await_chem(8.0, func() -> bool: return resets9[0] >= 1), "fragchem: reset() inside fragment_burned_out is quiet")
		await await_seconds(0.5)
		check(resets9[0] == 1, "fragchem: the reset handler emits once (%d)" % resets9[0])
		b9.queue_free()
	w9.free()
	v9.free()

	# Merging a half-burning fragment leaves the burning half burning and the other half at rest.
	var w10 := VoxelWorld.new()
	w10.bounds_size = Vector3i(4, 4, 4)
	w10.cell_size = 0.5
	w10.material_set = fire_set()
	root.add_child(w10)
	w10.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3)
	w10.build_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(2, 0.5, 0.5), 1)
	var v10 := VoxelViewer.new()
	v10.position = Vector3(16, 8, 16)
	root.add_child(v10)
	check(await await_ready(w10, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "fragchem: the merge wall is ready")
	var f10: VoxelFragment = w10.tear_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(2, 0.5, 0.5), 0)
	if f10 != null:
		var b10 := Node3D.new()
		b10.position = f10.get_center()
		root.add_child(b10)
		w10.track_fragment(f10, b10)
		w10.add_element_sphere(Vector3(14.5, 3, 16), 0.6, {"temperature": 600.0, "fire_strength": 1.0}, 6.0)
		check(await await_chem(8.0, func() -> bool: return f10.get_chemistry(Vector3(14.5, 3.25, 16)).burning), "fragchem: one end of the fragment is burning")
		w10.merge_fragment(f10, b10.global_transform)
		var lit10 := await await_chem(2.0, func() -> bool: return w10.get_chemistry(Vector3(14.5, 3.25, 16)).burning)
		check(lit10, "fragchem: the merged burning half keeps burning")
		check(not w10.get_chemistry(Vector3(17.5, 3.25, 16)).burning, "fragchem: the merged unlit half is at rest")
		b10.queue_free()
	w10.free()
	v10.free()

	# A lone burning fragment on inert terrain: terrain chemistry produces no transitions, so the fragment
	# queue must still drain (the guard used to return on the empty terrain queue).
	var w11 := VoxelWorld.new()
	w11.bounds_size = Vector3i(4, 4, 4)
	w11.cell_size = 0.5
	w11.material_set = wood_set(1)
	root.add_child(w11)
	w11.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3) # inert ground, top y = 2
	w11.build_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(0.5, 0.5, 0.5), 1) # wood, clear of the ground
	var v11 := VoxelViewer.new()
	v11.position = Vector3(16, 8, 16)
	root.add_child(v11)
	check(await await_ready(w11, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "fragchem: the lone fragment is ready")
	var f11: VoxelFragment = w11.tear_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(0.5, 0.5, 0.5), 0)
	check(f11 != null, "fragchem: the lone fragment was torn")
	if f11 != null:
		var b11 := Node3D.new()
		b11.position = f11.get_center()
		root.add_child(b11)
		w11.track_fragment(f11, b11)
		var start11 := f11.get_volume()
		var gone11: Array = []
		w11.fragment_burned_out.connect(func(_f: VoxelFragment) -> void: gone11.append(true))
		# The element stays inside the fragment, so no terrain cell is heated and terrain chemistry stays quiet.
		w11.add_element_sphere(Vector3(15.5, 3, 16), 0.5, {"temperature": 600.0, "fire_strength": 1.0}, 6.0)
		check(await await_chem(8.0, func() -> bool: return f11.is_burning()), "fragchem: the lone fragment catches fire")
		check(await await_chem(12.0, func() -> bool: return f11.get_volume() < start11 - 0.2), "fragchem: the lone fragment loses volume with no terrain chemistry (%.2f of %.2f)" % [f11.get_volume(), start11])
		check(await await_chem(12.0, func() -> bool: return not gone11.is_empty()), "fragchem: the lone fragment burns out (%d)" % gone11.size())
		b11.queue_free()
	w11.free()
	v11.free()

	# A flame point is the centre of a burning cell of the piece, so it reads back as burning and solid there,
	# also after the piece's body turns.
	var w12 := VoxelWorld.new()
	w12.bounds_size = Vector3i(4, 4, 4)
	w12.cell_size = 0.5
	w12.material_set = wood_set(1)
	root.add_child(w12)
	w12.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3) # inert ground, top y = 2
	w12.build_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(6, 0.5, 0.5), 1) # a 12 m wooden bar
	var v12 := VoxelViewer.new()
	v12.position = Vector3(16, 8, 16)
	root.add_child(v12)
	check(await await_ready(w12, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "fragchem: the flame bar is ready")
	var f12: VoxelFragment = w12.tear_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(6, 0.5, 0.5), 0)
	check(f12 != null, "fragchem: the flame bar was torn")
	if f12 != null:
		var b12 := Node3D.new()
		b12.position = f12.get_center()
		root.add_child(b12)
		w12.track_fragment(f12, b12)
		w12.add_element_sphere(Vector3(12, 3, 16), 0.6, {"temperature": 600.0, "fire_strength": 1.0}, 6.0)
		check(await await_chem(8.0, func() -> bool: return f12.is_burning()), "fragchem: the flame bar caught fire")
		await await_seconds(0.3) # a few ticks of spread, so more than the element's own cell burns
		var box12 := AABB(Vector3(9, 2.2, 9), Vector3(14, 1.6, 14)) # the bar, clear of the ground's cells
		var pts12 := w12.get_burning_points(box12, 256)
		var inside12 := 0
		for p in pts12:
			if f12.get_density(p) > 0.0 and f12.get_chemistry(p).burning:
				inside12 += 1
		check(pts12.size() >= 4 and inside12 == pts12.size(),
				"fragchem: every flame point sits in a burning cell of the piece (%d of %d)" % [inside12, pts12.size()])
		b12.rotation_degrees.y = 90.0
		await await_seconds(0.5) # a snapshot at the turned pose
		var pts12b := w12.get_burning_points(box12, 256)
		var inside12b := 0
		for p in pts12b:
			if f12.get_density(p) > 0.0 and f12.get_chemistry(p).burning:
				inside12b += 1
		check(pts12b.size() >= 4 and inside12b == pts12b.size(),
				"fragchem: turned, every flame point still sits in a burning cell (%d of %d)" % [inside12b, pts12b.size()])
		b12.queue_free()
	w12.free()
	v12.free()

	# A released piece leaves the world's chemistry: no stats entry, no tracking, and no more cells burnt away.
	var w13 := VoxelWorld.new()
	w13.bounds_size = Vector3i(4, 4, 4)
	w13.cell_size = 0.5
	w13.material_set = slow_fire_set()
	root.add_child(w13)
	w13.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3)
	w13.build_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(1, 1, 1), 1)
	var v13 := VoxelViewer.new()
	v13.position = Vector3(16, 8, 16)
	root.add_child(v13)
	check(await await_ready(w13, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "fragchem: the release-test block is ready")
	w13.add_element_sphere(Vector3(15.5, 3, 16), 1.0, {"temperature": 600.0, "fire_strength": 1.0}, 6.0)
	check(await await_chem(8.0, func() -> bool: return w13.get_chemistry(Vector3(15.5, 3, 16)).burning), "fragchem: the release-test block caught fire")
	var f13: VoxelFragment = w13.tear_box(Transform3D(Basis(), Vector3(15.5, 3, 16)), Vector3(0.9, 0.9, 0.9), 0)
	check(f13 != null and f13.is_burning(), "fragchem: the release-test piece is burning")
	if f13 != null:
		var b13 := Node3D.new()
		b13.position = f13.get_center()
		root.add_child(b13)
		w13.track_fragment(f13, b13)
		var before13: int = w13.get_stats()["fragments"]
		w13.release_fragment(f13)
		check(not w13.is_fragment_tracked(f13), "fragchem: a released piece is untracked")
		check(w13.get_stats()["fragments"] == before13 - 1,
				"fragchem: a released piece leaves get_stats (%d -> %d)" % [before13, w13.get_stats()["fragments"]])
		var vol13 := f13.get_volume()
		await await_seconds(1.0)
		check(absf(f13.get_volume() - vol13) < 1e-5,
				"fragchem: a released piece stops burning (%.2f -> %.2f)" % [vol13, f13.get_volume()])
		b13.queue_free()
	w13.free()
	v13.free()

	# A piece cut from a burning fragment before its first tick keeps the fire: its cells come from the tear's
	# own seeds, not from a snapshot that has not seen it yet.
	var w14 := VoxelWorld.new()
	w14.bounds_size = Vector3i(4, 4, 4)
	w14.cell_size = 0.5
	w14.material_set = slow_fire_set()
	root.add_child(w14)
	w14.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3) # inert ground, top y = 2
	w14.build_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(5, 0.5, 0.5), 1) # a 10 m wooden bar
	var v14 := VoxelViewer.new()
	v14.position = Vector3(16, 8, 16)
	root.add_child(v14)
	check(await await_ready(w14, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "fragchem: the fresh-cut bar is ready")
	w14.add_element_sphere(Vector3(12.5, 3, 16), 1.0, {"temperature": 600.0, "fire_strength": 1.0}, 20.0)
	check(await await_chem(8.0, func() -> bool: return w14.get_chemistry(Vector3(12.5, 3, 16)).burning), "fragchem: the fresh-cut bar caught fire")
	var f14: VoxelFragment = w14.tear_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(4.5, 0.5, 0.5), 0)
	check(f14 != null and f14.is_burning(), "fragchem: the fresh-cut bar is burning as a whole")
	if f14 != null:
		var bp14 := Node3D.new() # a dig needs a tracked node; tracking does not re-seed the piece
		bp14.position = f14.get_center()
		root.add_child(bp14)
		w14.track_fragment(f14, bp14)
		var pieces14: Array = []
		w14.fragment_split.connect(func(_f: VoxelFragment, ps: Array) -> void: pieces14.append_array(ps))
		# Cut in the same frame as the tear, so no chemistry tick has seen the parent yet. The fire is in the
		# smaller half (x < 14), which is the one that becomes a piece.
		f14.dig_box(Transform3D(Basis(), Vector3(14, 3, 16)), Vector3(0.25, 1.0, 1.0), 0, false)
		check(await await_chem(5.0, func() -> bool: return not pieces14.is_empty()), "fragchem: the fresh tear splits (%d)" % pieces14.size())
		if not pieces14.is_empty():
			var piece14: VoxelFragment = pieces14[0]
			check(piece14.is_burning(), "fragchem: a piece cut before the parent's first tick is still burning")
			var bq14 := Node3D.new()
			bq14.position = piece14.get_center()
			root.add_child(bq14)
			w14.track_fragment(piece14, bq14)
			check(piece14.is_burning(), "fragchem: the fresh-cut piece is still burning once tracked")
			bq14.queue_free()
		bp14.queue_free()
	w14.free()
	v14.free()

	# A chemistry hole reaches collision too: once the piece has merged boxes, update_body installs them, not
	# the hull it had while uncarved. Melting ice removes cells through the same transition path a burn uses.
	var w15 := VoxelWorld.new()
	w15.bounds_size = Vector3i(4, 4, 4)
	w15.cell_size = 0.5
	w15.material_set = melt_set()
	root.add_child(w15)
	w15.build_box(Transform3D(Basis(), Vector3(16, 8, 16)), Vector3(4.5, 0.5, 4.5), 1) # an ice slab
	var v15 := VoxelViewer.new()
	v15.position = Vector3(16, 12, 16)
	root.add_child(v15)
	check(await await_ready(w15, AABB(Vector3(8, 4, 8), Vector3(16, 10, 16))), "fragchem: the melt-collision slab is ready")
	var f15: VoxelFragment = w15.tear_box(Transform3D(Basis(), Vector3(16, 8, 16)), Vector3(4, 0.5, 4), 0)
	check(f15 != null, "fragchem: the melt-collision piece was torn")
	if f15 != null:
		var b15 := Node3D.new()
		b15.position = f15.get_center()
		root.add_child(b15)
		w15.track_fragment(f15, b15)
		var body15 := RigidBody3D.new()
		root.add_child(body15)
		f15.update_body(body15) # uncarved: the hull, one shape
		check(body15.get_shape_owners().size() == 1, "fragchem: an uncarved piece's body is one hull (%d)" % body15.get_shape_owners().size())
		await await_seconds(0.2) # the tear's own state lands before the measurement
		var start15 := f15.get_volume()
		w15.add_element_sphere(Vector3(16, 8, 16), 1.5, {"temperature": 100.0}, 20.0) # a hole through the middle
		check(await await_chem(10.0, func() -> bool: return f15.get_volume() < start15 - 0.5),
				"fragchem: the melt-collision piece loses cells (%.2f of %.2f)" % [f15.get_volume(), start15])
		check(await await_chem(5.0, func() -> bool: return f15.get_collision_boxes().size() > 1),
				"fragchem: after the chemistry hole the piece has merged boxes (%d)" % f15.get_collision_boxes().size())
		f15.update_body(body15)
		check(body15.get_shape_owners().size() == f15.get_collision_boxes().size(),
				"fragchem: a chemistry hole reaches collision (%d shapes, %d boxes)" % [body15.get_shape_owners().size(), f15.get_collision_boxes().size()])
		body15.free()
		b15.queue_free()
	w15.free()
	v15.free()

	# On a world moved by (0, 30, 0) and turned 90 degrees, a burning piece on a body scaled by 2 goes out
	# once flood_height (global y) is above it, and keeps burning while flood_height is below it.
	var w16 := VoxelWorld.new()
	w16.bounds_size = Vector3i(4, 4, 4)
	w16.cell_size = 0.5
	w16.material_set = slow_fire_set()
	w16.position = Vector3(0, 30, 0)
	w16.rotation_degrees = Vector3(0, 0, 90)
	root.add_child(w16)
	w16.build_box(Transform3D(Basis(), Vector3(-16, 46, 16)), Vector3(1.5, 1.5, 1.5), 1)
	var v16 := VoxelViewer.new()
	v16.position = Vector3(-16, 50, 16)
	root.add_child(v16)
	check(await await_ready(w16, AABB(Vector3(-24, 38, 8), Vector3(16, 16, 16))), "fragchem: the moved, turned flood world is ready")
	var f16: VoxelFragment = w16.tear_box(Transform3D(Basis(), Vector3(-16, 46, 16)), Vector3(1.0, 1.0, 1.0), 0)
	check(f16 != null, "fragchem: the moved, turned flood piece was torn")
	if f16 != null:
		var b16 := Node3D.new()
		b16.position = f16.get_center()
		b16.scale = Vector3(2, 2, 2)
		root.add_child(b16)
		w16.track_fragment(f16, b16)
		w16.add_element_sphere(Vector3(-16, 46, 16), 1.2, {"temperature": 600.0, "fire_strength": 1.0}, 1.5)
		check(await await_chem(8.0, func() -> bool: return f16.is_burning()), "fragchem: the moved, turned piece caught fire")
		w16.flood_height = 44.3
		await await_seconds(1.5)
		check(f16.is_burning(), "fragchem: the piece keeps burning while flood_height is below it")
		w16.flood_height = 47.7
		check(await await_chem(4.0, func() -> bool: return not f16.is_burning()), "fragchem: the flood puts a piece out on a moved, turned world")
		check(f16.get_volume() > 0.0, "fragchem: the flooded piece did not burn away (%.2f)" % f16.get_volume())
		b16.queue_free()
	w16.free()
	v16.free()

	# On a world turned 180 degrees about x, a mid-lit piece burns toward global up first.
	var w17 := VoxelWorld.new()
	w17.bounds_size = Vector3i(4, 4, 4)
	w17.cell_size = 0.5
	w17.material_set = slow_fire_set()
	w17.rotation_degrees = Vector3(180, 0, 0)
	root.add_child(w17)
	var col17 := Vector3(16, -16, -16)
	w17.build_box(Transform3D(Basis(), col17), Vector3(0.75, 7.0, 0.75), 1)
	var v17 := VoxelViewer.new()
	v17.position = col17 + Vector3(0, 0, 6)
	v17.chemistry_distance = 30.0
	root.add_child(v17)
	check(await await_ready(w17, AABB(Vector3(12, -24, -20), Vector3(8, 16, 8))), "fragchem: the inverted-world column is ready")
	var f17: VoxelFragment = w17.tear_box(Transform3D(Basis(), col17), Vector3(1.0, 7.5, 1.0), 0)
	check(f17 != null, "fragchem: the inverted-world column was torn")
	if f17 != null:
		var b17 := Node3D.new()
		b17.position = f17.get_center()
		b17.rotation_degrees = Vector3(180, 0, 0)
		root.add_child(b17)
		w17.track_fragment(f17, b17)
		var top17 := col17 + Vector3(0, 5.75, 0)
		var bot17 := col17 + Vector3(0, -5.75, 0)
		check(f17.get_density(top17) > 0.5 and f17.get_density(bot17) > 0.5, "fragchem: both ends of the inverted column are solid")
		w17.add_element_sphere(col17, 0.8, {"temperature": 600.0, "fire_strength": 1.0}, 1.0)
		var top_first := [false]
		var saw_any := await await_chem(10.0, func() -> bool:
			var t: bool = f17.get_chemistry(top17).burning
			var b: bool = f17.get_chemistry(bot17).burning
			if t or b:
				top_first[0] = t and not b
				return true
			return false)
		check(saw_any and top_first[0], "fragchem: on a world turned 180 about x, a mid-lit piece burns toward global up first (top %s, bot %s)"
				% [f17.get_chemistry(top17).burning, f17.get_chemistry(bot17).burning])
		b17.queue_free()
	w17.free()
	v17.free()

	# Task 9: summaries equal means computed from get_chemistry at every solid cell of a half-burning piece,
	# within 1 C and 0.01; a piece that goes quiet returns to rest values; after reset() nothing from the old
	# world is read.
	var w18 := VoxelWorld.new()
	w18.bounds_size = Vector3i(4, 4, 4)
	w18.cell_size = 0.5
	w18.material_set = slow_fire_set()
	root.add_child(w18)
	w18.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3)
	w18.build_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(3.0, 0.5, 0.5), 1, true)
	var v18 := VoxelViewer.new()
	v18.position = Vector3(16, 10, 16)
	root.add_child(v18)
	check(await await_ready(w18, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "fragchem: the half-burning summary world is ready")
	var f18: VoxelFragment = w18.tear_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(3.0, 0.5, 0.5), 0)
	check(f18 != null, "fragchem: the half-burning piece was torn")
	if f18 != null:
		var b18 := Node3D.new()
		b18.position = f18.get_center()
		root.add_child(b18)
		w18.track_fragment(f18, b18)
		w18.add_element_sphere(Vector3(13.5, 3.0, 16.0), 0.7, {"temperature": 600.0, "fire_strength": 1.0}, 8.0)
		w18.add_element_sphere(Vector3(18.5, 3.0, 16.0), 0.7, {"wetness": 0.6, "charge": 0.4}, 8.0)
		var ready18 := await await_chem(6.0, func() -> bool:
			return f18.is_burning() and f18.get_chemistry(Vector3(13.5, 3.0, 16.0)).burning and not f18.get_chemistry(Vector3(18.5, 3.0, 16.0)).burning and f18.get_wetness() > 0.01 and f18.get_charge() > 0.005)
		check(ready18, "fragchem: the piece is half-burning with wet/charged end")
		var sum_t := 0.0
		var sum_w := 0.0
		var sum_c := 0.0
		var solid_n := 0
		for ix in range(24, 41):
			for iy in range(4, 9):
				for iz in range(30, 35):
					var p := Vector3(ix * 0.5, iy * 0.5, iz * 0.5)
					if f18.get_density(p) > 0.5:
						var cell_chem := f18.get_chemistry(p + Vector3(0.01, 0.01, 0.01))
						sum_t += float(cell_chem.temperature)
						sum_w += float(cell_chem.wetness)
						sum_c += float(cell_chem.charge)
						solid_n += 1
		check(solid_n > 0, "fragchem: counted solid cells of half-burning piece (%d)" % solid_n)
		if solid_n > 0:
			var mean_t := sum_t / solid_n
			var mean_w := sum_w / solid_n
			var mean_c := sum_c / solid_n
			check(absf(f18.get_temperature() - mean_t) <= 1.0,
					"fragchem: half-burning temperature summary matches solid-cell mean (%.2f vs %.2f)" % [f18.get_temperature(), mean_t])
			check(absf(f18.get_wetness() - mean_w) <= 0.01,
					"fragchem: half-burning wetness summary matches solid-cell mean (%.4f vs %.4f)" % [f18.get_wetness(), mean_w])
			check(absf(f18.get_charge() - mean_c) <= 0.01,
					"fragchem: half-burning charge summary matches solid-cell mean (%.4f vs %.4f)" % [f18.get_charge(), mean_c])
		# Half-burning split summary (fill_fragment_state on split_fragment, before the child piece ticks):
		# cut at x = 15.5 so the smaller split piece [13.0..15.0] carries the burning end plus unlit cells,
		# and compare its synchronous split summary against parent's snapshot cells.
		var sp18_pieces: Array = []
		w18.fragment_split.connect(func(_pf: VoxelFragment, ps: Array) -> void: sp18_pieces.append_array(ps))
		var p_cells_t: Array = []
		var p_cells_w: Array = []
		var p_cells_c: Array = []
		var p_cells_pos: Array = []
		for ix in range(25, 32): # x in [12.5, 15.5], covers the smaller split piece [13.0..15.0] after cutting at x = 15.5
			for iy in range(4, 9):
				for iz in range(30, 35):
					var p := Vector3(ix * 0.5, iy * 0.5, iz * 0.5)
					if f18.get_density(p) > 0.5:
						var cc := f18.get_chemistry(p + Vector3(0.01, 0.01, 0.01))
						p_cells_pos.append(p)
						p_cells_t.append(float(cc.temperature))
						p_cells_w.append(float(cc.wetness))
						p_cells_c.append(float(cc.charge))
		f18.dig_box(Transform3D(Basis(), Vector3(15.5, 3.0, 16.0)), Vector3(0.25, 1.0, 1.0), 0, true)
		var got_sp18 := await await_chem(5.0, func() -> bool: return not sp18_pieces.is_empty())
		check(got_sp18, "fragchem: half-burning piece splits cleanly")
		if got_sp18:
			var child18: VoxelFragment = sp18_pieces[0]
			var child_sync_t := child18.get_temperature()
			var child_sync_w := child18.get_wetness()
			var child_sync_c := child18.get_charge()
			var bc18 := Node3D.new()
			bc18.position = b18.position # split child keeps parent's local frame origin
			root.add_child(bc18)
			w18.track_fragment(child18, bc18)
			var exp_t := 0.0
			var exp_w := 0.0
			var exp_c := 0.0
			var exp_n := 0
			for idx in p_cells_pos.size():
				if child18.get_density(p_cells_pos[idx]) > 0.5:
					exp_t += p_cells_t[idx]
					exp_w += p_cells_w[idx]
					exp_c += p_cells_c[idx]
					exp_n += 1
			check(exp_n > 0, "fragchem: counted solid cells of split child (%d)" % exp_n)
			if exp_n > 0:
				check(absf(child_sync_t - exp_t / exp_n) <= 1.0,
						"fragchem: split child summary temp matches solid-cell mean before tick (%.2f vs %.2f)" % [child_sync_t, exp_t / exp_n])
				check(absf(child_sync_w - exp_w / exp_n) <= 0.01,
						"fragchem: split child summary wetness matches solid-cell mean before tick (%.4f vs %.4f)" % [child_sync_w, exp_w / exp_n])
				check(absf(child_sync_c - exp_c / exp_n) <= 0.01,
						"fragchem: split child summary charge matches solid-cell mean before tick (%.4f vs %.4f)" % [child_sync_c, exp_c / exp_n])
			bc18.queue_free()
		# After reset(), nothing from the old world is read.
		w18.reset()
		check(w18.get_stats().fragments == 0, "fragchem: reset drops tracked fragment count to 0")
		check(not w18.is_fragment_tracked(f18), "fragchem: reset untracks the old fragment")
		check(w18.get_burning_points(AABB(Vector3(0, 0, 0), Vector3(64, 64, 64)), 64).is_empty(),
				"fragchem: reset clears burning points from the old world")
		check(not w18.get_chemistry(Vector3(13.5, 3.0, 16.0)).burning and absf(w18.get_chemistry(Vector3(13.5, 3.0, 16.0)).temperature - 20.0) < 0.01,
				"fragchem: reset clears terrain chemistry from the old world")
		check(f18.get_chemistry(Vector3(13.5, 3.0, 16.0)).is_empty(),
				"fragchem: old fragment returns empty chemistry after reset")
		w18.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3)
		w18.build_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(1.0, 0.5, 0.5), 1, true)
		var f18_new: VoxelFragment = w18.tear_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(1.0, 0.5, 0.5), 0)
		check(f18_new != null, "fragchem: new piece torn after reset")
		if f18_new != null:
			var b18n := Node3D.new()
			b18n.position = f18_new.get_center()
			root.add_child(b18n)
			w18.track_fragment(f18_new, b18n)
			await await_seconds(0.4)
			check(not f18_new.is_burning() and absf(f18_new.get_temperature() - 20.0) < 0.01,
					"fragchem: new piece after reset stays at rest (%.2f C)" % f18_new.get_temperature())
			check(w18.get_burning_points(AABB(Vector3(0, 0, 0), Vector3(64, 64, 64)), 64).is_empty(),
					"fragchem: no old-world burning points appear on ticks after reset")
			b18n.queue_free()
		b18.queue_free()
	w18.free()
	v18.free()

	# A piece that goes quiet returns to rest values (and clears its CUSTOM0 bytes).
	var quiet_defs: Array[VoxelMaterialDef] = []
	for i in 2:
		var qd := VoxelMaterialDef.new()
		if i == 1:
			qd.chem_electrical_resistivity = 0.0 # fast charge decay without Joule heating
		quiet_defs.append(qd)
	var quiet_set := VoxelMaterialSet.new()
	quiet_set.materials = quiet_defs
	var w19 := VoxelWorld.new()
	w19.bounds_size = Vector3i(4, 4, 4)
	w19.cell_size = 0.5
	w19.material_set = quiet_set
	root.add_child(w19)
	w19.build_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(1.0, 0.5, 0.5), 1, true)
	var v19 := VoxelViewer.new()
	v19.position = Vector3(16, 8, 16)
	root.add_child(v19)
	check(await await_ready(w19, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "fragchem: the quiet-return world is ready")
	var f19: VoxelFragment = w19.tear_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(1.0, 0.5, 0.5), 0)
	check(f19 != null, "fragchem: the quiet-return piece was torn")
	if f19 != null:
		var b19 := Node3D.new()
		b19.position = f19.get_center()
		root.add_child(b19)
		w19.track_fragment(f19, b19)
		w19.add_element_sphere(Vector3(16, 3, 16), 1.5, {"charge": 0.4}, 0.4)
		check(await await_chem(2.0, func() -> bool: return f19.get_charge() > 0.05),
				"fragchem: the piece took charge (%.3f)" % f19.get_charge())
		var quiet19 := await await_chem(4.0, func() -> bool: return f19.get_charge() == 0.0)
		check(quiet19 and f19.get_charge() == 0.0 and absf(f19.get_temperature() - 20.0) < 1e-4 and f19.get_wetness() == 0.0 and not f19.is_burning(),
				"fragchem: a piece that goes quiet returns to rest values (chg %.4f, T %.2f)" % [f19.get_charge(), f19.get_temperature()])
		await await_seconds(0.7) # allow the final 2 Hz vertex rest write to land
		var vc19 := f19.get_vertex_chemistry()
		var max_a19 := 0
		for k in range(3, vc19.size(), 4):
			max_a19 = maxi(max_a19, vc19[k])
		check(vc19.size() > 0 and max_a19 == 0,
				"fragchem: a piece that goes quiet clears vertex chemistry to rest (max A = %d)" % max_a19)
		b19.queue_free()
	w19.free()
	v19.free()


## A fragment's per-vertex chemistry (CUSTOM0, RGBA8): the mesh's local positions and its bytes, read off one
## surface, so byte 4*i belongs to vertex i.
func vertex_chem(f: VoxelFragment) -> Array:
	if f.get_mesh() == null or f.get_mesh().get_surface_count() == 0:
		return [PackedVector3Array(), PackedByteArray()]
	var arrays := f.get_mesh().surface_get_arrays(0)
	return [arrays[Mesh.ARRAY_VERTEX], f.get_vertex_chemistry()]


## The lowest local x a fragment's mesh reaches; the body is at the local origin, so it is also where an end is.
func look_low_x(f: VoxelFragment) -> float:
	var lo := 1e20
	for p in vertex_chem(f)[0]:
		lo = minf(lo, p.x)
	return lo


## Which of a fragment's two x ends carry fire (CUSTOM0's B byte): x = the low x end, y = the high x end.
## The body sits at the fragment's local origin unrotated, so local x orders the ends as the world does.
func look_fire_ends(f: VoxelFragment) -> Vector2i:
	var vc := vertex_chem(f)
	var pos: PackedVector3Array = vc[0]
	var chem: PackedByteArray = vc[1]
	if pos.is_empty() or chem.size() != pos.size() * 4:
		return Vector2i.ZERO
	var lo := 1e20
	var hi := -1e20
	for p in pos:
		lo = minf(lo, p.x)
		hi = maxf(hi, p.x)
	var out := Vector2i.ZERO
	for i in pos.size():
		if chem[i * 4 + 2] == 0:
			continue
		if pos[i].x < (lo + hi) * 0.5:
			out.x = 1
		else:
			out.y = 1
	return out


## Live fragments Task 6: a fragment's look (per-vertex CUSTOM0) carries the fire at the lit end only, and a
## resting fragment's bytes never change.
func fragment_look_checks() -> void:
	var w := VoxelWorld.new()
	w.bounds_size = Vector3i(4, 4, 4)
	w.cell_size = 0.5
	w.material_set = wood_set(1)
	root.add_child(w)
	w.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3) # ground, top y = 2
	w.build_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(6, 0.5, 0.5), 1) # a 12 m wooden bar
	w.build_box(Transform3D(Basis(), Vector3(16, 3, 4)), Vector3(4, 0.5, 0.5), 1) # a second bar, away from the fire
	var v := VoxelViewer.new()
	v.position = Vector3(16, 8, 16)
	root.add_child(v)
	check(await await_ready(w, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "fraglook: the bars are ready")
	# The long bar, torn resting, then its low x end lit from inside: the look must follow the cells, not the body.
	var f: VoxelFragment = w.tear_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(6, 0.5, 0.5), 0)
	check(f != null, "fraglook: the long bar was torn")
	if f != null:
		var b := Node3D.new()
		b.position = f.get_center()
		root.add_child(b)
		w.track_fragment(f, b)
		w.add_element_sphere(f.get_center() + Vector3(look_low_x(f) + 0.5, 0.0, 0.0), 0.4,
			{"temperature": 600.0, "fire_strength": 1.0}, 6.0)
		var shown := await await_chem(2.0, func() -> bool: return look_fire_ends(f) == Vector2i(1, 0))
		var ends := look_fire_ends(f)
		check(shown and ends.x > 0, "fraglook: within 2 s the lit end's vertices carry fire")
		check(ends.y == 0, "fraglook: every vertex at the far end stays dark (ends %s)" % ends)
		b.queue_free()
	# A resting bar: its bytes must not change at all over 2 s.
	var r: VoxelFragment = w.tear_box(Transform3D(Basis(), Vector3(16, 3, 4)), Vector3(4, 0.5, 0.5), 0)
	check(r != null, "fraglook: the resting bar was torn")
	if r != null:
		var rb := Node3D.new()
		rb.position = r.get_center()
		root.add_child(rb)
		w.track_fragment(r, rb)
		await process_frame # its first snapshot
		var before: PackedByteArray = r.get_vertex_chemistry()
		check(before.size() > 0 and before.size() % 4 == 0, "fraglook: the resting fragment has per-vertex chemistry (%d bytes)" % before.size())
		await await_seconds(2.0)
		check(before == r.get_vertex_chemistry(), "fraglook: the resting fragment's bytes do not change over 2 s")
		rb.queue_free()
	w.free()
	v.free()


## Live fragments Task 2: carving, splitting, box collision, tear_box, signals and the worker jobs.
func fragment_checks() -> void:
	# Builds a block of stone at `at` and tears a `half`-sized slab out of it. The block is only as thick as the
	# slab, so a ball that falls through the slab falls into open air below.
	var make_slab := func(w: VoxelWorld, at: Vector3, half: Vector3) -> VoxelFragment:
		w.build_box(Transform3D(Basis(), at), Vector3(half.x + 2.0, half.y, half.z + 2.0), 3)
		return w.tear_box(Transform3D(Basis(), at), half, 0)
	# Puts a fragment on a body, tracks it and gives it collision.
	var spawn := func(w: VoxelWorld, f: VoxelFragment, at: Vector3, frozen: bool) -> RigidBody3D:
		var body := RigidBody3D.new()
		body.mass = maxf(f.get_volume() * 8.0, 1.0)
		var mi := MeshInstance3D.new()
		mi.mesh = f.get_mesh()
		body.add_child(mi)
		body.position = at
		body.freeze = frozen
		root.add_child(body)
		w.track_fragment(f, body)
		f.update_body(body)
		return body
	# A 0.5 m ball at `from`.
	var drop := func(from: Vector3) -> RigidBody3D:
		var ball := RigidBody3D.new()
		var cs := CollisionShape3D.new()
		cs.shape = SphereShape3D.new()
		ball.add_child(cs)
		ball.position = from
		root.add_child(ball)
		return ball

	# --- a ball rests on an uncarved slab, then falls through a 1 m hole dug in it ---
	var w1 := VoxelWorld.new()
	w1.bounds_size = Vector3i(8, 4, 8)
	w1.cell_size = 0.5
	root.add_child(w1)
	var at1 := Vector3(16, 8, 16)
	var slab1 := make_slab.call(w1, at1, Vector3(4, 0.5, 2)) as VoxelFragment
	check(slab1 != null and slab1.get_volume() > 30.0, "fragment: tear_box cuts a slab (%.2f m³)" % (slab1.get_volume() if slab1 else 0.0))
	var body1 := spawn.call(w1, slab1, slab1.get_center(), true) as RigidBody3D
	var ball1 := drop.call(at1 + Vector3(0, 6, 0)) as RigidBody3D
	await settle(180)
	check(absf(ball1.position.y - (at1.y + 1.0)) < 0.1, "fragment: an uncarved slab rests the ball (y = %.2f)" % ball1.position.y)
	ball1.free()
	var changes1 := [0]
	w1.fragment_changed.connect(func(_f: VoxelFragment, _r: Dictionary) -> void: changes1[0] += 1)
	var res1: Dictionary = slab1.dig_sphere(at1, 1.0, 0)
	check(res1.get("changed", false), "fragment: a dig changes the slab")
	check(await await_chem(5.0, func() -> bool: return changes1[0] >= 1), "fragment: fragment_changed fires once per dig")
	slab1.update_body(body1) # the game rewrites the body's shapes when the fragment changes
	check(slab1.get_collision_boxes().size() > 1, "fragment: the boxes show the hole (%d)" % slab1.get_collision_boxes().size())
	check(slab1.get_density(at1) < 0.5, "fragment: the mesh and the hole agree (density %.2f)" % slab1.get_density(at1))
	var ball2 := drop.call(at1 + Vector3(0, 6, 0)) as RigidBody3D
	await settle(180)
	check(ball2.position.y < at1.y - 0.5, "fragment: the ball falls through the hole (y = %.2f)" % ball2.position.y)
	ball2.free()
	var miss: Dictionary = slab1.dig_sphere(at1 + Vector3(50, 0, 0), 0.5, 0)
	check(not miss.get("changed", true), "fragment: a dig that misses changes nothing")
	await process_frame
	await process_frame
	check(changes1[0] == 1, "fragment: a miss fires no fragment_changed (%d)" % changes1[0])
	body1.free()
	w1.free()

	# --- the hole follows a body turned and moved, and a body scaled by 2 is treated as unscaled ---
	var w2 := VoxelWorld.new()
	w2.bounds_size = Vector3i(8, 4, 8)
	w2.cell_size = 0.5
	root.add_child(w2)
	var at2 := Vector3(16, 8, 16)
	var slab2 := make_slab.call(w2, at2, Vector3(3, 0.5, 3)) as VoxelFragment
	var body2 := spawn.call(w2, slab2, at2, true) as RigidBody3D
	body2.rotation_degrees.y = 40.0
	body2.position = Vector3(20, 10, 20)
	var pin2 := body2.global_transform * Vector3(1.0, 0, 0)
	var pout2 := body2.global_transform * Vector3(2.5, 0, 0)
	slab2.dig_sphere(pin2, 1.0, 0)
	check(slab2.get_density(pin2) < 0.5, "fragment: a turned body's hole follows it (%.2f)" % slab2.get_density(pin2))
	check(slab2.get_density(pout2) > 0.5, "fragment: outside the turned body's hole is solid (%.2f)" % slab2.get_density(pout2))
	var at3 := Vector3(40, 8, 16)
	var slab3 := make_slab.call(w2, at3, Vector3(3, 0.5, 3)) as VoxelFragment
	var body3 := spawn.call(w2, slab3, at3, true) as RigidBody3D
	body3.scale = Vector3(2, 2, 2)
	slab3.dig_sphere(body3.global_position, 1.0, 0)
	check(slab3.get_density(body3.global_position + Vector3(0.9, 0, 0)) < 0.5, "fragment: a body scaled by 2 is treated as unscaled (inside)")
	check(slab3.get_density(body3.global_position + Vector3(1.5, 0, 0)) > 0.5, "fragment: a body scaled by 2 is treated as unscaled (outside)")
	body2.free()
	body3.free()
	w2.free()

	# --- the same on a VoxelWorld that is itself moved and turned ---
	var w2r := VoxelWorld.new()
	w2r.bounds_size = Vector3i(8, 4, 8)
	w2r.cell_size = 0.5
	w2r.position = Vector3(5, 0, -5)
	w2r.rotation_degrees.y = 30.0
	root.add_child(w2r)
	var at4 := Vector3(16, 8, 16)
	var slab4 := make_slab.call(w2r, at4, Vector3(3, 0.5, 3)) as VoxelFragment
	var c4 := slab4.get_center()
	var body4 := spawn.call(w2r, slab4, c4, true) as RigidBody3D
	slab4.dig_sphere(c4, 1.0, 0)
	check(slab4.get_density(c4) < 0.5, "fragment: a moved and turned world's hole follows the global point")
	var com4 := slab4.get_center_of_mass()
	check(slab4.get_density(body4.global_transform * (com4 + Vector3(0.5, 0, 0))) > 0.5, "fragment: outside the moved world's hole is solid")
	body4.free()
	w2r.free()

	# --- cutting a slab fires fragment_split with one piece and conserves volume ---
	var w4 := VoxelWorld.new()
	w4.bounds_size = Vector3i(8, 4, 8)
	w4.cell_size = 0.5
	root.add_child(w4)
	var at5 := Vector3(16, 8, 16)
	var slab5 := make_slab.call(w4, at5, Vector3(4, 0.5, 2)) as VoxelFragment
	var body5 := spawn.call(w4, slab5, slab5.get_center(), true) as RigidBody3D
	var start5 := slab5.get_volume()
	var pieces5: Array = []
	var results5: Array = []
	w4.fragment_split.connect(func(_f: VoxelFragment, ps: Array) -> void: pieces5.append_array(ps))
	w4.fragment_changed.connect(func(_f: VoxelFragment, r: Dictionary) -> void: results5.append(r))
	slab5.dig_box(Transform3D(Basis(), at5), Vector3(0.25, 1.0, 3.0), 0, false)
	check(await await_chem(5.0, func() -> bool: return pieces5.size() >= 1), "fragment: cutting fires fragment_split")
	check(pieces5.size() == 1, "fragment: one cut gives one piece (%d)" % pieces5.size())
	var piece5: VoxelFragment = pieces5[0]
	var removed5 := 0.0
	for r in results5:
		removed5 += (r as Dictionary).get("volume", 0.0)
	check(absf(slab5.get_volume() + piece5.get_volume() + removed5 - start5) < start5 * 0.02,
		"fragment: volume is conserved (%.2f + %.2f + %.2f vs %.2f)" % [slab5.get_volume(), piece5.get_volume(), removed5, start5])
	body5.free()
	w4.free()

	# --- two cutting digs in one frame give two distinct pieces, volume conserved ---
	var w5 := VoxelWorld.new()
	w5.bounds_size = Vector3i(8, 4, 8)
	w5.cell_size = 0.5
	root.add_child(w5)
	var at6 := Vector3(16, 8, 16)
	var slab6 := make_slab.call(w5, at6, Vector3(4, 0.5, 2)) as VoxelFragment
	var body6 := spawn.call(w5, slab6, slab6.get_center(), true) as RigidBody3D
	var start6 := slab6.get_volume()
	var pieces6: Array = []
	var results6: Array = []
	w5.fragment_split.connect(func(_f: VoxelFragment, ps: Array) -> void: pieces6.append_array(ps))
	w5.fragment_changed.connect(func(_f: VoxelFragment, r: Dictionary) -> void: results6.append(r))
	slab6.dig_box(Transform3D(Basis(), at6 + Vector3(-2, 0, 0)), Vector3(0.25, 1.0, 3.0), 0, false)
	slab6.dig_box(Transform3D(Basis(), at6 + Vector3(2, 0, 0)), Vector3(0.25, 1.0, 3.0), 0, false)
	check(await await_chem(5.0, func() -> bool: return pieces6.size() >= 2), "fragment: two cuts in one frame fire two splits")
	check(pieces6.size() == 2, "fragment: two cuts give two pieces (%d)" % pieces6.size())
	var uniq := {}
	for p in pieces6:
		uniq[(p as VoxelFragment).get_instance_id()] = true
	check(uniq.size() == 2, "fragment: the two pieces are distinct")
	var removed6 := 0.0
	for r in results6:
		removed6 += (r as Dictionary).get("volume", 0.0)
	var kept6 := slab6.get_volume()
	for p in pieces6:
		kept6 += (p as VoxelFragment).get_volume()
	check(absf(kept6 + removed6 - start6) < start6 * 0.02,
		"fragment: two cuts conserve volume (%.2f + %.2f vs %.2f)" % [kept6, removed6, start6])
	body6.free()
	w5.free()

	# --- digging everything reports empty once; the next dig changes nothing ---
	var w6 := VoxelWorld.new()
	w6.bounds_size = Vector3i(8, 4, 8)
	w6.cell_size = 0.5
	root.add_child(w6)
	var at7 := Vector3(16, 8, 16)
	var slab7 := make_slab.call(w6, at7, Vector3(2, 0.5, 2)) as VoxelFragment
	var body7 := spawn.call(w6, slab7, slab7.get_center(), true) as RigidBody3D
	var changes7 := [0]
	var last7: Array = [{}]
	w6.fragment_changed.connect(func(_f: VoxelFragment, r: Dictionary) -> void:
		changes7[0] += 1
		last7[0] = r)
	var res7: Dictionary = slab7.dig_box(Transform3D(Basis(), at7), Vector3(10, 10, 10), 0, false)
	check(res7.get("empty", false), "fragment: digging everything reports empty")
	check(await await_chem(5.0, func() -> bool: return changes7[0] >= 1), "fragment: the empty change fires")
	check((last7[0] as Dictionary).get("empty", false), "fragment: fragment_changed carries empty")
	var res7b: Dictionary = slab7.dig_sphere(at7, 1.0, 0)
	check(not res7b.get("changed", true), "fragment: the next dig on an empty fragment changes nothing")
	body7.free()
	w6.free()

	# --- freeing the body the frame after a dig, and reset() inside a handler, are quiet ---
	var w7 := VoxelWorld.new()
	w7.bounds_size = Vector3i(8, 4, 8)
	w7.cell_size = 0.5
	root.add_child(w7)
	var at8 := Vector3(16, 8, 16)
	var slab8 := make_slab.call(w7, at8, Vector3(2, 0.5, 2)) as VoxelFragment
	var body8 := spawn.call(w7, slab8, at8, true) as RigidBody3D
	slab8.dig_sphere(at8, 1.0, 0)
	body8.queue_free()
	for i in 60:
		await process_frame
	check(true, "fragment: freeing the body the frame after a dig is quiet")
	w7.free()

	var w7b := VoxelWorld.new()
	w7b.bounds_size = Vector3i(8, 4, 8)
	w7b.cell_size = 0.5
	root.add_child(w7b)
	var at9 := Vector3(16, 8, 16)
	var slab9 := make_slab.call(w7b, at9, Vector3(2, 0.5, 2)) as VoxelFragment
	var body9 := spawn.call(w7b, slab9, at9, true) as RigidBody3D
	var resets := [0]
	w7b.fragment_changed.connect(func(_f: VoxelFragment, _r: Dictionary) -> void:
		resets[0] += 1
		w7b.reset())
	slab9.dig_sphere(at9, 1.0, 0)
	for i in 60:
		await process_frame
	check(true, "fragment: reset() inside fragment_changed does not crash")
	body9.free()
	w7b.free()

	# --- a carved slab lying on the ground stays put ---
	var w8 := VoxelWorld.new()
	w8.bounds_size = Vector3i(8, 4, 8)
	w8.cell_size = 0.5
	root.add_child(w8)
	w8.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(10, 1, 10), 3) # ground, top y = 2
	var view8 := VoxelViewer.new()
	view8.position = Vector3(16, 6, 16)
	root.add_child(view8)
	check(await await_ready(w8, AABB(Vector3(10, 0, 10), Vector3(12, 6, 12))), "fragment: the carved-slab ground is ready")
	var at10 := Vector3(16, 2.5, 16)
	var slab10 := make_slab.call(w8, at10, Vector3(2, 0.5, 2)) as VoxelFragment
	var box10 := slab10.get_mesh().get_aabb()
	var rest10 := Vector3(16, 2.0 - box10.position.y + 0.02, 20) # clear ground, bottom on the surface
	var body10 := spawn.call(w8, slab10, rest10, false) as RigidBody3D
	slab10.dig_sphere(rest10 + Vector3(1, 0, 0), 0.5, 0) # off-centre, so the slab keeps its support
	await await_chem(5.0, func() -> bool: return slab10.get_collision_boxes().size() > 0)
	slab10.update_body(body10) # the carved boxes replace the hull
	await settle(240) # settle onto the boxes first
	var p0 := body10.global_position
	await settle(120)
	check(body10.global_position.distance_to(p0) < 0.05, "fragment: a carved slab at rest stays put (%.3f m)" % body10.global_position.distance_to(p0))
	body10.free()
	view8.free()
	w8.free()

	# --- update_body keeps velocity and is idempotent ---
	var w9 := VoxelWorld.new()
	w9.bounds_size = Vector3i(8, 4, 8)
	w9.cell_size = 0.5
	root.add_child(w9)
	var at11 := Vector3(16, 8, 16)
	var slab11 := make_slab.call(w9, at11, Vector3(2, 0.5, 2)) as VoxelFragment
	var body11 := RigidBody3D.new()
	root.add_child(body11)
	body11.linear_velocity = Vector3(1, 2, 3)
	slab11.update_body(body11)
	var n1 := PhysicsServer3D.body_get_shape_count(body11.get_rid())
	slab11.update_body(body11)
	var n2 := PhysicsServer3D.body_get_shape_count(body11.get_rid())
	check(body11.linear_velocity.distance_to(Vector3(1, 2, 3)) < 0.01, "fragment: update_body keeps linear_velocity")
	check(n1 == n2 and n1 >= 1, "fragment: update_body twice leaves the shape count (%d, %d)" % [n1, n2])
	body11.free()
	w9.free()

	# --- fragments_touch and get_fragments_in ---
	var w10 := VoxelWorld.new()
	w10.bounds_size = Vector3i(8, 4, 8)
	w10.cell_size = 0.5
	root.add_child(w10)
	var atA := Vector3(14, 8, 16)
	var atB := Vector3(16, 8, 16)
	var fa := make_slab.call(w10, atA, Vector3(1, 0.5, 1)) as VoxelFragment
	var fb := make_slab.call(w10, atB, Vector3(1, 0.5, 1)) as VoxelFragment
	var ba := spawn.call(w10, fa, atA, true) as RigidBody3D
	var bb := spawn.call(w10, fb, atB, true) as RigidBody3D
	check(w10.fragments_touch(fa, fb), "fragment: two slabs placed flush touch")
	var in10: Array = w10.get_fragments_in(AABB(Vector3(10, 6, 10), Vector3(10, 4, 10)))
	check(in10.size() == 2, "fragment: get_fragments_in finds both slabs (%d)" % in10.size())
	fa.dig_box(Transform3D(Basis(), atA + Vector3(1, 0, 0)), Vector3(0.6, 1.0, 1.5), 0, false) # the whole touching face
	check(not w10.fragments_touch(fa, fb), "fragment: digging the touching part away breaks contact")
	ba.free()
	bb.free()
	w10.free()

	# --- merging after carving keeps the hole ---
	var w11 := VoxelWorld.new()
	w11.bounds_size = Vector3i(8, 4, 8)
	w11.cell_size = 0.5
	root.add_child(w11)
	var at12 := Vector3(16, 8, 16)
	var slab12 := make_slab.call(w11, at12, Vector3(2, 0.5, 2)) as VoxelFragment
	var body12 := spawn.call(w11, slab12, slab12.get_center(), true) as RigidBody3D
	slab12.dig_sphere(at12 + Vector3(0.5, 0, 0), 0.75, 0)
	var merged := w11.merge_fragment(slab12, Transform3D(Basis(), at12))
	check(merged.get("changed", false), "fragment: merging after carving changes the terrain")
	check(w11.get_density(at12 + Vector3(0.5, 0, 0)) < 0.5, "fragment: the carved hole survives the merge (%.2f)" % w11.get_density(at12 + Vector3(0.5, 0, 0)))
	body12.free()
	w11.free()

	# --- merging a piece cut from a carved slab keeps the hole ---
	var w14 := VoxelWorld.new()
	w14.bounds_size = Vector3i(8, 4, 8)
	w14.cell_size = 0.5
	root.add_child(w14)
	var at14 := Vector3(16, 8, 16)
	var slab14 := make_slab.call(w14, at14, Vector3(4, 0.5, 2)) as VoxelFragment
	var body14 := spawn.call(w14, slab14, slab14.get_center(), true) as RigidBody3D
	slab14.dig_sphere(at14 + Vector3(1.5, 0, 0), 0.75, 0) # the hole, in the part that stays
	var pieces14: Array = []
	w14.fragment_split.connect(func(_f: VoxelFragment, ps: Array) -> void: pieces14.append_array(ps))
	slab14.dig_box(Transform3D(Basis(), at14), Vector3(0.25, 1.0, 3.0), 0, false) # cut the left part off
	check(await await_chem(5.0, func() -> bool: return pieces14.size() >= 1), "fragment: the cut gives a piece to merge")
	var piece14: VoxelFragment = pieces14[0]
	var merged14 := w14.merge_fragment(piece14, body14.global_transform)
	check(merged14.get("changed", false), "fragment: merging a split piece changes the terrain")
	check(w14.get_density(at14 + Vector3(1.5, 0, 0)) < 0.5, "fragment: the hole survives merging a split piece (%.2f)" % w14.get_density(at14 + Vector3(1.5, 0, 0)))
	body14.free()
	w14.free()

	# --- an untracked fragment refuses a dig ---
	var w12 := VoxelWorld.new()
	w12.bounds_size = Vector3i(8, 4, 8)
	w12.cell_size = 0.5
	root.add_child(w12)
	var at13 := Vector3(16, 8, 16)
	var slab13 := make_slab.call(w12, at13, Vector3(2, 0.5, 2)) as VoxelFragment
	var r12: Dictionary = slab13.dig_sphere(at13, 1.0, 0)
	check(not r12.get("changed", true), "fragment: an untracked fragment refuses a dig (changed %s)" % r12.get("changed", true))
	w12.free()

	# --- tear_box rejects a half extent over 8 m ---
	var w13 := VoxelWorld.new()
	w13.bounds_size = Vector3i(8, 4, 8)
	w13.cell_size = 0.5
	root.add_child(w13)
	w13.build_box(Transform3D(Basis(), Vector3(16, 8, 16)), Vector3(10, 2, 10), 3)
	var bad: VoxelFragment = w13.tear_box(Transform3D(Basis(), Vector3(16, 8, 16)), Vector3(8.5, 1, 1), 0)
	check(bad == null, "fragment: tear_box rejects a half extent over 8 m")
	w13.free()


func _initialize() -> void:
	var endless := VoxelWorld.new() # not in the tree: get_world_size() must report zero, and free() keeps it out of the leak check
	check(endless.get_world_size() == Vector3.ZERO, "endless world reports zero size")
	endless.free()
	var w := VoxelWorld.new()
	w.bounds_size = Vector3i(6, 4, 6)
	w.cell_size = 0.5
	root.add_child(w)
	w.build_box(Transform3D(Basis(), Vector3(24, 6, 24)), Vector3(20, 4, 20), 3) # slab, top face at y = 10
	var cam := Camera3D.new()
	cam.position = Vector3(24, 14, 24)
	root.add_child(cam)
	cam.make_current()
	var ball := RigidBody3D.new()
	var cs := CollisionShape3D.new()
	cs.shape = SphereShape3D.new() # radius 0.5
	ball.add_child(cs)
	ball.position = Vector3(24, 12, 24)
	ball.freeze = true
	root.add_child(ball)

	check(await await_ready(w, AABB(Vector3(16, 4, 16), Vector3(16, 12, 16))), "the area under the ball is ready")
	var s := w.get_stats()
	check(s.triangles > 1000 and s.bodies > 0, "meshed: %d triangles, %d colliders, %.2f ms/chunk" % [s.triangles, s.bodies, s.mesh_ms])

	ball.freeze = false
	await settle(150)
	check(absf(ball.position.y - 10.5) < 0.05, "ball rests on the slab (y = %.3f, want 10.5)" % ball.position.y)

	var hit := w.raycast(Vector3(24.3, 20, 24.1), Vector3.DOWN, 30.0)
	check(not hit.is_empty() and absf(hit.position.y - 10.0) < 0.05 and hit.normal.y > 0.99 and hit.material == 3, "voxel raycast: %s" % hit)

	var dug := w.dig_sphere(Vector3(24, 10, 24), 3.0, 1)
	check(dug.changed and absf(dug.volume - 56.5) < 4.0, "dig removes a half sphere (%.1f m³, want 56.5)" % dug.volume)
	ball.sleeping = false
	await settle(200)
	check(absf(ball.position.y - 7.5) < 0.15, "ball falls into the crater and stops on its floor (y = %.3f, want 7.5)" % ball.position.y)

	ball.position = Vector3(24, 14, 24)
	ball.linear_velocity = Vector3.ZERO
	w.build_box(Transform3D(Basis(), Vector3(24, 9, 24)), Vector3(4, 2, 4), 7) # refill the crater, top face at y = 11
	await settle(200)
	check(absf(ball.position.y - 11.5) < 0.05, "ball lands on freshly built terrain (y = %.3f, want 11.5)" % ball.position.y)

	var mats := VoxelMaterialSet.new()
	var defs: Array[VoxelMaterialDef] = []
	for i in 4: # ids 0..3, so id 3 exists to make unbreakable
		var d := VoxelMaterialDef.new()
		d.hardness = 255 if i == 3 else 0
		defs.append(d)
	mats.materials = defs
	w.material_set = mats
	check(not w.dig_sphere(Vector3(10, 9, 10), 2.0, 5).changed, "unbreakable material resists digging")

	# A set with only entry 0 leaves every other id to entry 0's def, hardness included.
	var w2 := VoxelWorld.new()
	w2.bounds_size = Vector3i(2, 2, 2)
	w2.cell_size = 0.5
	root.add_child(w2)
	w2.build_box(Transform3D(Basis(), Vector3(2, 2, 2)), Vector3(1.5, 1.5, 1.5), 9) # unlisted id
	var single := VoxelMaterialSet.new()
	var d0 := VoxelMaterialDef.new()
	d0.hardness = 255
	var only: Array[VoxelMaterialDef] = [d0]
	single.materials = only
	w2.material_set = single
	check(not w2.dig_sphere(Vector3(2, 2, 2), 1.0, 0).changed, "unlisted material id inherits entry 0 hardness")
	# inner_material: a dig repaints the surface it exposes. Editing the def in place re-applies the table.
	d0.hardness = 0
	d0.inner_material = 2
	w2.dig_sphere(Vector3(2, 3.5, 2), 1.1, 0)
	var floor_hit := w2.raycast(Vector3(2, 6, 2), Vector3.DOWN, 10.0)
	check(floor_hit.get("material", -1) == 2, "dig exposes the inner material (%s)" % floor_hit)
	w2.free()

	# The material set must reach the shader: 32 slots of colour and pattern parameters, entry 0 carrying
	# the def's values. This is the only automated check that the uniforms are wired at all.
	var shader: Shader = load("res://addons/dk_voxel/voxel_terrain.gdshader")
	check(shader != null, "terrain shader loads")
	var sm := ShaderMaterial.new()
	sm.shader = shader
	var shader_def := VoxelMaterialDef.new()
	shader_def.color_a = Color(0.25, 0.5, 0.75)
	shader_def.roughness = 0.42
	var shader_set := VoxelMaterialSet.new()
	var shader_defs: Array[VoxelMaterialDef] = [shader_def]
	shader_set.materials = shader_defs
	var mw := VoxelWorld.new()
	mw.material = sm
	mw.material_set = shader_set
	# The world pushes these straight to the RenderingServer (never as ShaderMaterial properties), so read them
	# there. The headless dummy renderer stores no material params: the check needs a real renderer.
	var color_a: PackedColorArray = []
	var params: Array = []
	if DisplayServer.get_name() == "headless":
		print("  skip  material uniforms (headless renderer stores no params; run without --headless)")
	else:
		color_a = RenderingServer.material_get_param(sm.get_rid(), "color_a")
		var color_b: PackedColorArray = RenderingServer.material_get_param(sm.get_rid(), "color_b")
		params = RenderingServer.material_get_param(sm.get_rid(), "params")
		check(color_a.size() == 32 and color_b.size() == 32 and params.size() == 32,
				"material uniforms fill 32 slots (color_a %d, color_b %d, params %d)" % [color_a.size(), color_b.size(), params.size()])
	if color_a.size() == 32 and params.size() == 32:
		var p0: Vector4 = params[0]
		check(color_a[0].is_equal_approx(Color(0.25, 0.5, 0.75)) and is_equal_approx(p0.x, 0.3) and is_equal_approx(p0.y, 0.42),
				"material set reaches the shader (color_a %s, params %s)" % [color_a[0], p0])
	mw.free()

	# Textures reach the shader as one array layer per material id, from real Texture2D resources.
	var tex_world := VoxelWorld.new()
	var shader_mat := ShaderMaterial.new()
	shader_mat.shader = shader
	var albedo_img := Image.create(4, 4, false, Image.FORMAT_RGBA8)
	albedo_img.fill(Color(1.0, 0.0, 0.0))
	var albedo_tex := ImageTexture.create_from_image(albedo_img)
	var def0 := VoxelMaterialDef.new()
	def0.albedo = albedo_tex
	var tex_defs: Array[VoxelMaterialDef] = [def0]
	var tex_set := VoxelMaterialSet.new()
	tex_set.materials = tex_defs
	tex_world.material = shader_mat
	tex_world.material_set = tex_set
	var packed: Texture2DArray = tex_world.get_material_array(0)
	check(packed != null and packed.get_layers() == 32, "albedo packs 32 layers (%s)" % [packed])
	var rough_packed: Texture2DArray = tex_world.get_material_array(2)
	var ao_packed: Texture2DArray = tex_world.get_material_array(3)
	check(rough_packed != null and rough_packed.get_layers() == 32 and ao_packed != null and ao_packed.get_layers() == 32,
			"roughness and AO pack 32 layers each (%s, %s)" % [rough_packed, ao_packed])
	# get_layer_data() needs a renderer that keeps image data; --headless uses the dummy driver, which does
	# not. When it is readable the layer's pixels are checked; when it is not, the array's size and identity
	# still prove the packing ran. Task 7's --shot run is the visual proof of the pixels.
	var can_read := packed != null and packed.get_layer_data(0) != null
	print("  ..  array layers %s" % ["readable" if can_read else "unreadable (dummy renderer)"])
	if can_read:
		var layer0 := packed.get_layer_data(0)
		check(layer0.get_pixel(0, 0).r > 0.9 and layer0.get_pixel(0, 0).g < 0.1, "layer 0 is the def's own texture")
		# Unset maps must be white, so the scalar roughness and the baked voxel AO keep the whole say.
		check(rough_packed.get_layer_data(2).get_pixel(0, 0).r > 0.99 and ao_packed.get_layer_data(2).get_pixel(0, 0).r > 0.99,
				"a def without maps packs flat 1.0 roughness and AO")
	else:
		check(packed.get_width() == 1024 and packed.get_height() == 1024, "the arrays are packed at the common size (%dx%d)" % [packed.get_width(), packed.get_height()])

	# Swapping the texture in place repacks, and so does replacing the set's materials array. A repack gives a
	# new array object, which is observable even when the layer data is not.
	var packed_before := packed
	var green_img := Image.create(4, 4, false, Image.FORMAT_RGBA8)
	green_img.fill(Color(0.0, 1.0, 0.0))
	def0.albedo = ImageTexture.create_from_image(green_img)
	packed = tex_world.get_material_array(0)
	if can_read:
		check(packed.get_layer_data(0).get_pixel(0, 0).g > 0.9, "editing a def's texture reaches the shader")
	else:
		check(packed != null and packed != packed_before, "editing a def's texture repacks the arrays")
	packed_before = packed
	var rough_before := rough_packed
	def0.roughness_map = ImageTexture.create_from_image(green_img)
	check(tex_world.get_material_array(2) != rough_before, "editing a def's roughness map repacks the arrays")
	var def0b := VoxelMaterialDef.new()
	def0b.albedo = albedo_tex
	var swapped: Array[VoxelMaterialDef] = [def0b]
	tex_set.materials = swapped
	packed = tex_world.get_material_array(0)
	if can_read:
		check(packed.get_layer_data(0).get_pixel(0, 0).r > 0.9, "replacing materials repacks")
	else:
		check(packed != null and packed != packed_before, "replacing materials repacks")

	# Odd sizes must not break packing, and a def with no textures must still produce a layer.
	var tiny_img := Image.create(1, 1, false, Image.FORMAT_RGBA8)
	tiny_img.fill(Color(0.2, 0.4, 0.6))
	var big_img := Image.create(512, 512, false, Image.FORMAT_RGBA8)
	big_img.fill(Color(0.6, 0.2, 0.2))
	var bare := VoxelMaterialDef.new()
	var odd: Array[VoxelMaterialDef] = []
	for i in 33: # one past the cap: packed to 32, no error, no crash
		var d := VoxelMaterialDef.new()
		d.albedo = ImageTexture.create_from_image(tiny_img if i % 2 == 0 else big_img)
		odd.append(d)
	odd[0] = bare
	var odd_set := VoxelMaterialSet.new()
	odd_set.materials = odd
	# A set first, then a material: this ShaderMaterial starts with nothing packed, so a pack that is skipped
	# leaves the albedo array unset and this fails.
	var odd_world := VoxelWorld.new()
	var odd_mat := ShaderMaterial.new()
	odd_mat.shader = shader
	odd_world.material_set = odd_set
	odd_world.material = odd_mat
	var odd_packed: Texture2DArray = odd_world.get_material_array(0)
	check(odd_packed != null and odd_packed.get_layers() == 32 and odd_packed.get_width() == 1024,
			"mixed sizes and an over-long set pack 32 layers at the common size (%s)" % [odd_packed])

	# An id past the cap is legal voxel data: it must mesh and render without error and must not wrap.
	var over := VoxelWorld.new()
	over.bounds_size = Vector3i(2, 2, 2)
	over.cell_size = 0.5
	root.add_child(over)
	over.build_box(Transform3D(Basis(), Vector3(2, 2, 2)), Vector3(1.5, 1.5, 1.5), 40)
	var far_hit := over.raycast(Vector3(2, 10, 2), Vector3.DOWN, 30.0)
	check(not far_hit.is_empty() and far_hit.material == 40, "an id past the cap survives the edit and the mesh (material %d)" % far_hit.get("material", -1))
	over.free()

	# The shader's own MATERIAL_SLOTS literal must agree with what the C++ packs.
	var shader_text := FileAccess.get_file_as_string("res://addons/dk_voxel/voxel_terrain.gdshaderinc")
	var slots_re := RegEx.create_from_string("MATERIAL_SLOTS\\s*=\\s*(\\d+)")
	var found := slots_re.search(shader_text)
	check(found != null and packed != null and found.get_string(1).to_int() == packed.get_layers(),
			"the shader's MATERIAL_SLOTS matches the packed array layer count (%s vs %s)" % [found, packed])

	# A world with no material set at all still gets bindable arrays.
	var bare_world := VoxelWorld.new()
	var bare_mat := ShaderMaterial.new()
	bare_mat.shader = shader
	bare_world.material = bare_mat
	var bare_packed: Texture2DArray = bare_world.get_material_array(0)
	check(bare_packed != null and bare_packed.get_layers() == 32, "no material set still packs 32 layers")
	bare_world.free()
	tex_world.free()
	odd_world.free()

	# Every changed edit announces the shape's global bounds.
	var edits: Array = []
	w.terrain_edited.connect(func(aabb: AABB, result: Dictionary) -> void: edits.append([aabb, result]))
	var dig_at := Vector3(30, 10, 30)
	w.dig_sphere(dig_at, 2.0, 255) # the slab is material 3, which the set above made unbreakable
	check(edits.size() == 1, "terrain_edited fires (fired %d times)" % edits.size())
	if edits.size() == 1:
		var box: AABB = edits[0][0]
		var result: Dictionary = edits[0][1]
		check(box.has_point(dig_at) and result.get("changed", false), "terrain_edited carries the edit bounds %s" % box)
	w.free()

	# A second viewer brings collision with it, even where the camera is far away.
	var w3 := VoxelWorld.new()
	w3.bounds_size = Vector3i(24, 4, 6)
	w3.cell_size = 0.5
	root.add_child(w3)
	w3.build_box(Transform3D(Basis(), Vector3(96, 6, 24)), Vector3(94, 4, 20), 3) # slab, top face at y = 10
	var cam3 := Camera3D.new()
	cam3.position = Vector3(10, 14, 24)
	root.add_child(cam3)
	cam3.make_current()
	var viewer := VoxelViewer.new()
	viewer.position = Vector3(180, 14, 24)
	viewer.collision_distance = 30.0
	root.add_child(viewer)
	var ball3 := RigidBody3D.new()
	var cs3 := CollisionShape3D.new()
	cs3.shape = SphereShape3D.new() # radius 0.5
	ball3.add_child(cs3)
	ball3.position = Vector3(180, 12, 24)
	ball3.freeze = true
	root.add_child(ball3)
	check(await await_ready(w3, AABB(Vector3(176, 8, 20), Vector3(8, 8, 8))), "the area under the second viewer's ball is ready")
	ball3.freeze = false
	await settle(150)
	check(absf(ball3.position.y - 10.5) < 0.05, "second viewer gets collision (y = %.3f, want 10.5)" % ball3.position.y)
	ball3.free()
	viewer.free()
	w3.free()
	cam3.free()

	# Endless: one viewer streams a cylinder of chunks, edits survive being unloaded and reloaded.
	var w4 := VoxelWorld.new()
	w4.cell_size = 0.5
	var gen := DemoTerrainGenerator.new()
	gen.seed = 3
	w4.generator = gen
	root.add_child(w4)
	var v := VoxelViewer.new()
	v.position = Vector3(0, 40, 0)
	root.add_child(v)
	var area := AABB(Vector3(-4, 0, -4), Vector3(8, 64, 8))
	check(await await_ready(w4, area), "endless area around the viewer is ready")
	check(await await_idle(w4), "endless world settled after the first load")
	check(w4.get_visibility_errors() == 0, "far levels: every chunk shows the right level after the first load (%d wrong)" % w4.get_visibility_errors())
	var base := w4.get_stats()
	check(base.skirted_meshes > 0 and base.skirted_meshes * 2 < base.meshes, "near skirts only where level 1 takes over (%d of %d meshes)" % [base.skirted_meshes, base.meshes])
	print("  ..  endless at x = 0: %d chunks, %d meshes, %d bodies, %d pending" % [base.chunks, base.meshes, base.bodies, base.pending])
	var g := w4.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0)
	check(not g.is_empty(), "endless raycast hits the ground (y = %.2f)" % g.get("position", Vector3.ZERO).y)
	var ground_y: float = g.position.y
	check(w4.dig_sphere(g.position, 3.0, 255).changed, "endless crater dug")

	v.position = Vector3(600, 40, 0)
	var unloaded := false
	var vis_errors := 0
	for i in 900:
		await process_frame
		vis_errors += w4.get_visibility_errors() # mid-stream: levels load and unload around the move
		if w4.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0).is_empty():
			unloaded = true
			break
	check(unloaded, "far chunks unload when the viewer moves")
	check(await await_ready(w4, AABB(Vector3(596, 0, -4), Vector3(8, 64, 8))), "endless area at x = 600 is ready")
	check(await await_idle(w4), "endless world settled after the move")
	check(vis_errors == 0 and w4.get_visibility_errors() == 0, "far levels: the right level stays on screen while the viewer teleports (%d wrong)" % (vis_errors + w4.get_visibility_errors()))
	w4.visible = false
	await process_frame
	check(w4.get_visibility_errors() == 0, "far levels: a hidden world hides every chunk")
	w4.visible = true
	await process_frame
	check(w4.get_visibility_errors() == 0, "far levels: a shown world brings the right level back")
	var moved := w4.get_stats()
	print("  ..  endless at x = 600: %d chunks, %d meshes, %d bodies, %d pending" % [moved.chunks, moved.meshes, moved.bodies, moved.pending])
	check(moved.meshes <= base.meshes * 1.2 and moved.bodies <= base.bodies * 1.2,
			"teleport frees far chunks (meshes %d -> %d, bodies %d -> %d)" % [base.meshes, moved.meshes, base.bodies, moved.bodies])

	v.position = Vector3(0, 40, 0)
	check(await await_ready(w4, area), "endless area reloads at the old viewer position")
	var back := w4.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0)
	check(not back.is_empty() and back.position.y < ground_y - 2.5, "endless crater survives unload (y %.2f -> %.2f)" % [ground_y, back.get("position", Vector3.ZERO).y])

	# A restored chunk stays authoritative: a second unload/reload must keep the crater too.
	v.position = Vector3(600, 40, 0)
	for i in 900:
		await process_frame
		if w4.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0).is_empty():
			break
	v.position = Vector3(0, 40, 0)
	check(await await_ready(w4, area), "endless area reloads a second time")
	var back2 := w4.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0)
	check(not back2.is_empty() and back2.position.y < ground_y - 2.5, "endless crater survives two unload/reload round trips (y %.2f -> %.2f)" % [ground_y, back2.get("position", Vector3.ZERO).y])

	# reset() twice while workers are busy: no stale result may reach the new world.
	var busy := 0
	for i in 2:
		w4.reset()
		await process_frame
		busy = maxi(busy, w4.get_pending_count())
	check(busy > 0, "reset while busy had work in flight (%d)" % busy)
	check(await await_ready(w4, area), "endless area is ready after two resets")
	w4.free()
	v.free()

	# Collision bodies only exist at LOD0, so a viewer whose collision distance reaches past LOD1 must
	# not keep re-queueing LOD1 chunks for a body that can never be built.
	var w5 := VoxelWorld.new()
	w5.cell_size = 0.5
	var gen5 := DemoTerrainGenerator.new()
	gen5.seed = 5
	w5.generator = gen5
	root.add_child(w5)
	var v5 := VoxelViewer.new()
	v5.position = Vector3(0, 40, 0)
	v5.collision_distance = 400.0
	root.add_child(v5)
	check(await await_ready(w5, AABB(Vector3(-4, 0, -4), Vector3(8, 64, 8))), "wide collision area around the viewer is ready")
	check(await await_idle(w5), "wide collision world settled")
	w5.set_lod1_distance(w5.get_lod1_distance()) # a no-op property set still forces a rescan
	await process_frame
	await process_frame
	check(w5.get_pending_count() == 0, "collision clamp: a rescan leaves far chunks alone (%d pending)" % w5.get_pending_count())
	w5.free()
	v5.free()

	# A rotated world node must transform the whole AABB, not just two opposite corners.
	var w6 := VoxelWorld.new()
	w6.cell_size = 0.5
	w6.rotation_degrees.y = 30.0
	var gen6 := DemoTerrainGenerator.new()
	gen6.seed = 6
	w6.generator = gen6
	root.add_child(w6)
	var v6 := VoxelViewer.new()
	v6.position = Vector3(0, 40, 0) # at the world origin, so this is its local position too
	v6.view_distance = 160.0
	v6.vertical_view_distance = 96.0
	root.add_child(v6)
	check(await await_ready(w6, AABB(Vector3(-4, 0, -4), Vector3(8, 64, 8))), "rotated world area around the viewer is ready")
	check(await await_idle(w6), "rotated world settled")
	# This global square's local corners sit ~193 m from the viewer (outside the 160 m view distance),
	# while the two-corner diagonal stays inside: all 8 corners must be transformed.
	check(not w6.is_area_ready(AABB(Vector3(-100, 0, -100), Vector3(200, 64, 200)), false), "rotated world transforms all 8 corners of the area")
	w6.free()
	v6.free()

	# Saving: save_directory writes edited chunks, so a new world on the same directory loads the crater.
	var save_dir := "user://dkv_test_save"
	rm_dir(save_dir)
	var s7 := VoxelWorld.new()
	s7.cell_size = 0.5
	var gen7 := DemoTerrainGenerator.new()
	gen7.seed = 3
	s7.generator = gen7
	s7.save_directory = save_dir
	root.add_child(s7)
	var v7 := VoxelViewer.new()
	v7.position = Vector3(0, 40, 0)
	root.add_child(v7)
	check(await await_ready(s7, area), "save: endless area ready")
	check(await await_idle(s7), "save: endless world settled")
	await settle(100) # earlier worlds (all freed with queue_free) must be gone
	var g7 := s7.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0)
	var ground7: float = g7.position.y
	check(s7.dig_sphere(g7.position, 3.0, 255).changed, "save: endless crater dug")
	check(s7.save() == OK, "save() returns OK")
	s7.free()
	v7.free()

	var s8 := VoxelWorld.new()
	s8.cell_size = 0.5
	var gen8 := DemoTerrainGenerator.new()
	gen8.seed = 3
	s8.generator = gen8
	s8.save_directory = save_dir
	root.add_child(s8)
	var v8 := VoxelViewer.new()
	v8.position = Vector3(0, 40, 0)
	root.add_child(v8)
	check(await await_ready(s8, area), "save round trip: area ready in the new world")
	var back8 := s8.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0)
	check(not back8.is_empty() and back8.position.y < ground7 - 2.5, "save round trip restores the crater (y %.2f -> %.2f)" % [ground7, back8.get("position", Vector3.ZERO).y])
	s8.free()
	v8.free()

	# Freeing a world flushes its edited chunks even without an explicit save().
	rm_dir(save_dir)
	var s9 := VoxelWorld.new()
	s9.cell_size = 0.5
	var gen9 := DemoTerrainGenerator.new()
	gen9.seed = 3
	s9.generator = gen9
	s9.save_directory = save_dir
	root.add_child(s9)
	var v9 := VoxelViewer.new()
	v9.position = Vector3(0, 40, 0)
	root.add_child(v9)
	check(await await_ready(s9, area), "free without save: endless area ready")
	check(await await_idle(s9), "free without save: endless world settled")
	var g9 := s9.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0)
	var ground9: float = g9.position.y
	s9.dig_sphere(g9.position, 3.0, 255)
	s9.queue_free()
	await process_frame
	await process_frame

	var s10 := VoxelWorld.new()
	s10.cell_size = 0.5
	var gen10 := DemoTerrainGenerator.new()
	gen10.seed = 3
	s10.generator = gen10
	s10.save_directory = save_dir
	root.add_child(s10)
	var v10 := VoxelViewer.new()
	v10.position = Vector3(0, 40, 0)
	root.add_child(v10)
	check(await await_ready(s10, area), "free without save: area ready in the new world")
	var back10 := s10.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0)
	check(not back10.is_empty() and back10.position.y < ground9 - 2.5, "free without save keeps edits (y %.2f -> %.2f)" % [ground9, back10.get("position", Vector3.ZERO).y])
	s10.free()
	v10.free()
	v9.free()

	# A save written with another cell size is rejected, not loaded (the error text is expected).
	var s11 := VoxelWorld.new()
	s11.cell_size = 1.0
	var gen11 := DemoTerrainGenerator.new()
	gen11.seed = 3
	s11.generator = gen11
	s11.save_directory = save_dir
	root.add_child(s11)
	var v11 := VoxelViewer.new()
	v11.position = Vector3(0, 40, 0)
	root.add_child(v11)
	check(await await_ready(s11, area), "cell size mismatch: area ready")
	var back11 := s11.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0)
	print("  ..  cell size 1.0 ground y = %.2f (was %.2f)" % [back11.get("position", Vector3.ZERO).y, ground9])
	check(not back11.is_empty() and absf(back11.position.y - ground9) < 1.0, "cell size mismatch rejected (y %.2f, was %.2f)" % [back11.get("position", Vector3.ZERO).y, ground9])
	s11.free()
	v11.free()

	# A bounded world saves its edited chunks and rebuilds from the same directory.
	var bsave := "user://dkv_test_save_bounded"
	rm_dir(bsave)
	var b1 := VoxelWorld.new()
	b1.bounds_size = Vector3i(6, 4, 6)
	b1.cell_size = 0.5
	b1.save_directory = bsave
	root.add_child(b1)
	b1.build_box(Transform3D(Basis(), Vector3(24, 6, 24)), Vector3(20, 4, 20), 3) # slab, top face at y = 10
	var digc := Vector3(24, 10, 24)
	b1.dig_sphere(digc, 3.0, 255)
	check(b1.save() == OK, "bounded save() returns OK")
	b1.free()

	var b2 := VoxelWorld.new()
	b2.bounds_size = Vector3i(6, 4, 6)
	b2.cell_size = 0.5
	b2.save_directory = bsave
	root.add_child(b2)
	# The saved chunks are the whole edited slab, so the new world has it back without rebuilding it.
	var top := b2.raycast(Vector3(10, 20, 10), Vector3.DOWN, 30.0) # outside the crater
	check(not top.is_empty() and absf(top.position.y - 10.0) < 0.05, "bounded world loads its saved slab (top y = %.2f)" % top.get("position", Vector3.ZERO).y)
	var replay := b2.dig_sphere(digc, 3.0, 255)
	check(absf(replay.volume) < 1.0, "bounded world loads its save (replayed dig removes %.2f m³)" % replay.volume)
	var floor := b2.raycast(digc + Vector3(0, 10, 0), Vector3.DOWN, 30.0)
	check(not floor.is_empty() and absf(floor.position.y - 7.0) < 0.25, "bounded world loads the crater floor (y = %.2f)" % floor.get("position", Vector3.ZERO).y)
	b2.free()

	# A store entry must not shadow or overwrite a newer file: save after moving away and back.
	var s12_dir := "user://dkv_test_save_reload"
	rm_dir(s12_dir)
	var s12 := VoxelWorld.new()
	s12.cell_size = 0.5
	var gen12 := DemoTerrainGenerator.new()
	gen12.seed = 3
	s12.generator = gen12
	s12.save_directory = ""
	root.add_child(s12)
	var v12 := VoxelViewer.new()
	v12.position = Vector3(0, 40, 0)
	root.add_child(v12)
	check(await await_ready(s12, area), "reload: endless area ready")
	check(await await_idle(s12), "reload: endless world settled")
	var g12 := s12.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0)
	var ground12: float = g12.position.y
	check(s12.dig_sphere(g12.position, 3.0, 255).changed, "reload: endless crater dug")
	v12.position = Vector3(600, 40, 0) # the edited chunk unloads into the memory store
	for i in 900:
		await process_frame
		if s12.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0).is_empty():
			break
	s12.save_directory = s12_dir
	check(s12.save() == OK, "reload: store written after the move away")
	v12.position = Vector3(0, 40, 0) # loads the file; the stale store entry must not shadow it
	check(await await_ready(s12, area), "reload: endless area reloads")
	check(s12.dig_sphere(Vector3(0, 12.0, 0), 2.0, 255).changed, "reload: crater dug deeper")
	v12.position = Vector3(600, 40, 0)
	for i in 900:
		await process_frame
		if s12.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0).is_empty():
			break
	v12.position = Vector3(0, 40, 0)
	check(await await_ready(s12, area), "reload: endless area reloads after the second move")
	check(s12.save() == OK, "reload: save after the second move")
	s12.free()
	v12.free()

	var s13 := VoxelWorld.new()
	s13.cell_size = 0.5
	var gen13 := DemoTerrainGenerator.new()
	gen13.seed = 3
	s13.generator = gen13
	s13.save_directory = s12_dir
	root.add_child(s13)
	var v13 := VoxelViewer.new()
	v13.position = Vector3(0, 40, 0)
	root.add_child(v13)
	check(await await_ready(s13, area), "reload: area ready in the new world")
	var back13 := s13.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0)
	check(not back13.is_empty() and back13.position.y < ground12 - 3.5, "store entry does not overwrite a newer file (y %.2f -> %.2f)" % [ground12, back13.get("position", Vector3.ZERO).y])
	s13.free()
	v13.free()

	# A file whose body is shorter than its header says must be reported and fall back to the generator.
	var short_dir := "user://dkv_test_save_short"
	rm_dir(short_dir)
	var s14 := VoxelWorld.new()
	s14.cell_size = 0.5
	var gen14 := DemoTerrainGenerator.new()
	gen14.seed = 3
	s14.generator = gen14
	s14.save_directory = short_dir
	root.add_child(s14)
	var v14 := VoxelViewer.new()
	v14.position = Vector3(0, 40, 0)
	root.add_child(v14)
	check(await await_ready(s14, area), "short body: endless area ready")
	var g14 := s14.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0)
	var ground14: float = g14.position.y
	check(s14.dig_sphere(g14.position, 3.0, 255).changed, "short body: crater dug")
	check(s14.save() == OK, "short body: save() returns OK")
	var victim_path := short_dir.path_join("0_1_0.dkvc") # the chunk the dig centre sits in
	var victim_file := FileAccess.open_compressed(victim_path, FileAccess.READ, FileAccess.COMPRESSION_ZSTD)
	check(victim_file != null, "short body: save file exists (%s)" % victim_path)
	if victim_file != null:
		var magic := victim_file.get_32()
		var version := victim_file.get_16()
		var cell := victim_file.get_float()
		var gen_name := victim_file.get_pascal_string()
		var body := victim_file.get_buffer(victim_file.get_32())
		victim_file = null
		# The header now claims a body longer than the stream holds: the reader sees a short read.
		var corrupt := FileAccess.open_compressed(victim_path, FileAccess.WRITE, FileAccess.COMPRESSION_ZSTD)
		corrupt.store_32(magic)
		corrupt.store_16(version)
		corrupt.store_float(cell)
		corrupt.store_pascal_string(gen_name)
		corrupt.store_32(body.size() + 4096)
		corrupt.store_buffer(body)
		corrupt = null
	s14.free()
	v14.free()

	var s15 := VoxelWorld.new()
	s15.cell_size = 0.5
	var gen15 := DemoTerrainGenerator.new()
	gen15.seed = 3
	s15.generator = gen15
	s15.save_directory = short_dir
	root.add_child(s15)
	var v15 := VoxelViewer.new()
	v15.position = Vector3(0, 40, 0)
	root.add_child(v15)
	check(await await_ready(s15, area), "short body: area ready in the new world")
	var back15 := s15.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0)
	check(not back15.is_empty() and absf(back15.position.y - ground14) < 0.05, "short body falls back to generated terrain (y %.2f, was %.2f)" % [back15.get("position", Vector3.ZERO).y, ground14])
	s15.free()
	v15.free()

	# A save failure during reset() must not throw edits away: they stay in the memory store and a later
	# save() to a writable directory writes them. save_directory sits under a regular file, so every write
	# fails (the error text is expected).
	var blocker_path := "user://dkv_test_not_a_dir"
	var blocker := FileAccess.open(blocker_path, FileAccess.WRITE)
	check(blocker != null, "failed reset save: created the blocking file")
	blocker.store_string("not a directory")
	blocker = null
	var failed_dir := "user://dkv_test_save_failed_reset"
	rm_dir(failed_dir)
	var s16 := VoxelWorld.new()
	s16.cell_size = 0.5
	var gen16 := DemoTerrainGenerator.new()
	gen16.seed = 3
	s16.generator = gen16
	s16.save_directory = blocker_path.path_join("sub")
	root.add_child(s16)
	var v16 := VoxelViewer.new()
	v16.position = Vector3(0, 40, 0)
	root.add_child(v16)
	check(await await_ready(s16, area), "failed reset save: endless area ready")
	check(await await_idle(s16), "failed reset save: endless world settled")
	var g16 := s16.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0)
	var ground16: float = g16.position.y
	check(s16.dig_sphere(g16.position, 3.0, 255).changed, "failed reset save: crater dug")
	s16.reset() # the flush fails; the edit must survive in the store
	s16.save_directory = failed_dir
	check(s16.save() == OK, "failed reset save: a later save() succeeds")
	s16.free()
	v16.free()

	var s17 := VoxelWorld.new()
	s17.cell_size = 0.5
	var gen17 := DemoTerrainGenerator.new()
	gen17.seed = 3
	s17.generator = gen17
	s17.save_directory = failed_dir
	root.add_child(s17)
	var v17 := VoxelViewer.new()
	v17.position = Vector3(0, 40, 0)
	root.add_child(v17)
	check(await await_ready(s17, area), "failed reset save: area ready in the new world")
	var back17 := s17.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0)
	check(not back17.is_empty() and back17.position.y < ground16 - 2.5, "failed reset save keeps the edit (y %.2f -> %.2f)" % [ground16, back17.get("position", Vector3.ZERO).y])
	s17.free()
	v17.free()
	DirAccess.remove_absolute(ProjectSettings.globalize_path(blocker_path))
	rm_dir(failed_dir)

	# The level profile: the Blender-made demo level, bounded and generated up front.
	var lg := LevelTerrainGenerator.new()
	lg.level_path = "res://demo/levels/mini_level.dkvl"
	var size: Vector3 = lg.get_level_size()
	check(size.x > 10.0 and size.y > 10.0, "level profile: size read from the file (%s)" % size)
	var lw := VoxelWorld.new()
	lw.cell_size = 0.5
	lw.bounds_size = Vector3i((size / 8.0).ceil())
	lw.generator = lg
	var sp: Vector3 = lg.get_spawn_point()
	var lhit := lw.raycast(Vector3(sp.x, size.y, sp.z), Vector3.DOWN, size.y)
	check(not lhit.is_empty() and lhit.position.y < sp.y and lhit.material == 1, "level profile: grass under the spawn point (%s)" % lhit)
	check(lw.get_density(Vector3(1, 1, 1)) < 1.0, "level profile: outside every part is air")
	lw.free()

	# Tear a chunk off, drop it as a real body, fuse it back into the terrain somewhere else.
	var tw := VoxelWorld.new()
	tw.bounds_size = Vector3i(4, 2, 4)
	tw.cell_size = 0.5
	root.add_child(tw)
	tw.build_box(Transform3D(Basis(), Vector3(16, 4, 16)), Vector3(15, 3, 15), 3) # top face at y = 7
	var tcam := Camera3D.new()
	tcam.position = Vector3(16, 12, 16)
	root.add_child(tcam)
	tcam.make_current()
	check(await await_ready(tw, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "tear: ground ready")
	var frag: VoxelFragment = tw.tear_sphere(Vector3(16, 6.5, 16), 2.2, 0)
	check(frag != null and frag.get_volume() > 8.0 and frag.get_mesh().get_surface_count() == 1, "tear: fragment with a mesh (%.2f m³)" % (frag.get_volume() if frag else 0.0))
	check(tw.get_density(Vector3(16, 5.5, 16)) < 0.1, "tear: the terrain has a hole")
	check(frag.get_materials().get(3, 0.0) > 8.0, "tear: fragment knows its material")
	check(tw.tear_sphere(Vector3(16, 14, 16), 1.0, 0) == null, "tear: air gives no fragment")
	var chunk := RigidBody3D.new()
	var chunk_shape := CollisionShape3D.new()
	chunk_shape.shape = frag.get_mesh().create_convex_shape()
	chunk.add_child(chunk_shape)
	chunk.position = Vector3(6, 11, 6)
	root.add_child(chunk)
	await settle(180)
	check(chunk.position.y > 7.0 and chunk.position.y < 10.5, "tear: the chunk falls and lands on the ground (y = %.2f)" % chunk.position.y)
	var ground_before := tw.raycast(Vector3(6, 14, 6), Vector3.DOWN, 12.0).position.y as float
	var merged := tw.merge_fragment(frag, chunk.global_transform)
	chunk.free()
	check(merged.get("changed", false), "merge: terrain changed")
	var ground_after := tw.raycast(Vector3(6, 14, 6), Vector3.DOWN, 12.0).position.y as float
	check(ground_after > ground_before + 1.0, "merge: the chunk is terrain now (ground %.2f -> %.2f)" % [ground_before, ground_after])
	var refill := tw.merge_fragment(frag, Transform3D(Basis(), frag.get_center()))
	check(refill.changed and tw.get_density(Vector3(16, 5.5, 16)) > 0.9, "merge: fused back where it was torn from, the hole is filled")
	var tmat := ShaderMaterial.new()
	tmat.shader = load("res://addons/dk_voxel/voxel_terrain.gdshader")
	tw.material = tmat
	var fmat: ShaderMaterial = tw.get_fragment_material()
	check(fmat != tmat and fmat.get_shader_parameter(&"object_space") == true, "fragment material projects in object space")
	# The instance uniform lives in a variant: on the chunk shader it would reserve instance data for every chunk.
	var fshader: Shader = fmat.get_shader()
	check(fshader != null and fshader != tmat.get_shader() and fshader.get_code().contains("#define VOXEL_FRAGMENT"),
			"fragment material uses the shader variant that declares the instance uniform")
	if DisplayServer.get_name() == "headless":
		print("  skip  fragment material textures (headless renderer stores no params; run without --headless)")
	else:
		var falbedo: Variant = RenderingServer.material_get_param(fmat.get_rid(), &"albedo_tex")
		check(falbedo != null and falbedo == RenderingServer.material_get_param(tmat.get_rid(), &"albedo_tex"), "fragment material has the terrain's textures")
	tw.free()
	tcam.free()

	# Chemistry: a fire element burns a wooden box away through the normal remesh and collision path, and
	# the edit is announced with chemistry = true so game code can tell a burn-out from a dig.
	var c1 := VoxelWorld.new()
	c1.bounds_size = Vector3i(4, 4, 4)
	c1.cell_size = 0.5
	c1.material_set = wood_set(1)
	root.add_child(c1)
	c1.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3) # ground slab, top face y = 2
	c1.build_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(1, 1, 1), 1) # wooden box, y 2..4
	var cv1 := VoxelViewer.new()
	cv1.position = Vector3(16, 8, 16)
	root.add_child(cv1)
	var cb := RigidBody3D.new()
	var cbs := CollisionShape3D.new()
	cbs.shape = SphereShape3D.new() # radius 0.5
	cb.add_child(cbs)
	cb.position = Vector3(16, 7, 16)
	root.add_child(cb)
	check(await await_ready(c1, AABB(Vector3(8, 0, 8), Vector3(16, 14, 16))), "chemistry: the box area is ready")
	await settle(150)
	check(absf(cb.position.y - 4.5) < 0.1, "chemistry: the ball rests on the wooden box (y = %.2f, want 4.5)" % cb.position.y)
	var chem_edits: Array = []
	c1.terrain_edited.connect(func(_aabb: AABB, result: Dictionary) -> void:
		if result.get("chemistry", false):
			chem_edits.append(result))
	var e1: int = c1.add_element_sphere(Vector3(16, 3.8, 16), 0.6, {"temperature": 600.0, "fire_strength": 1.0}, 2.0)
	check(e1 >= 0, "chemistry: fire element added (id %d)" % e1)
	var burnt := await await_chem(15.0, func() -> bool: return c1.get_density(Vector3(16, 3, 16)) < 0.5)
	check(burnt, "chemistry: the wooden box burned away (density %.2f)" % c1.get_density(Vector3(16, 3, 16)))
	check(not chem_edits.is_empty(), "chemistry: terrain_edited fired with chemistry = true (%d edits)" % chem_edits.size())
	if not chem_edits.is_empty():
		check(chem_edits[0].get("changed", false) and chem_edits[0].get("chemistry", false), "chemistry: the edit carries changed and chemistry")
	cb.sleeping = false
	await settle(250)
	check(cb.position.y < 2.8, "chemistry: the ball falls through where the box stood (y = %.2f, want 2.5)" % cb.position.y)
	c1.free()
	cv1.free()
	cb.free()

	# Chemistry Task 10 fix: one gathered batch is drained over several frames, so a big melt does not spend
	# its whole apply_cells cost in one frame. A 4 m box of a material that melts at 100 C crosses the
	# threshold in one tick, so pre-fix the whole 512-change batch lands in one apply; the hook records the
	# largest slice any frame applied, and the edit must still cover the whole carried batch.
	var cm := VoxelWorld.new()
	cm.bounds_size = Vector3i(4, 4, 4)
	cm.cell_size = 0.5
	var melt_defs: Array[VoxelMaterialDef] = []
	for i in 3:
		var md := VoxelMaterialDef.new()
		if i == 1:
			md.chem_melt_temperature = 100.0
			md.chem_melted_material = 2
		melt_defs.append(md)
	var melt_set := VoxelMaterialSet.new()
	melt_set.materials = melt_defs
	cm.material_set = melt_set
	root.add_child(cm)
	cm.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3) # inert ground
	cm.build_box(Transform3D(Basis(), Vector3(16, 4, 16)), Vector3(2, 2, 2), 1) # 512 meltable cells
	var cmv := VoxelViewer.new()
	cmv.position = Vector3(16, 8, 16)
	root.add_child(cmv)
	check(await await_ready(cm, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "chemistry: the melt box area is ready")
	var melt_edits: Array = []
	cm.terrain_edited.connect(func(aabb: AABB, result: Dictionary) -> void:
		if result.get("chemistry", false):
			melt_edits.append([aabb, result]))
	cm.add_element_box(Transform3D(Basis(), Vector3(16, 4, 16)), Vector3(3, 3, 3), {temperature = 600.0}, 1.0)
	var melted := await await_chem(10.0, func() -> bool: return not melt_edits.is_empty())
	check(melted, "chemistry: the carried melt batch produced an edit (%d)" % melt_edits.size())
	check(cm.get_chem_max_batch() > 0 and cm.get_chem_max_batch() <= 128,
			"chemistry: no frame applies more than the 128-change budget (max %d of 512)" % cm.get_chem_max_batch())
	if not melt_edits.is_empty():
		check((melt_edits[0][0] as AABB).has_point(Vector3(16, 4, 16)), "chemistry: the edit covers the whole carried batch")
	check(cm.raycast(Vector3(16, 8, 16), Vector3.DOWN, 20.0).get("material", -1) == 2, "chemistry: the whole melt box reached its molten material")
	cm.free()
	cmv.free()

	# Chemistry Task 10 fix: a batch's chunk remeshes are paced too. A thin slab across sixteen chunks melts in
	# one gather; pre-fix every touched chunk was version-bumped (and its collision rebuilt) on one frame.
	var cp := VoxelWorld.new()
	cp.bounds_size = Vector3i(8, 8, 8)
	cp.cell_size = 1.0
	var pdefs: Array[VoxelMaterialDef] = []
	for i in 2:
		var pd := VoxelMaterialDef.new()
		if i == 1:
			pd.chem_melt_temperature = 100.0
			pd.chem_melted_material = 2
		pdefs.append(pd)
	var pset := VoxelMaterialSet.new()
	pset.materials = pdefs
	cp.material_set = pset
	root.add_child(cp)
	cp.build_box(Transform3D(Basis(), Vector3(32, 32, 32)), Vector3(20, 0.6, 20), 1) # slab over 4x4 chunk columns
	var cpv := VoxelViewer.new()
	cpv.position = Vector3(32, 40, 32)
	root.add_child(cpv)
	check(await await_ready(cp, AABB(Vector3(10, 30, 10), Vector3(55, 6, 55))), "chemistry: the paced-remesh slab is ready")
	cp.add_element_box(Transform3D(Basis(), Vector3(32, 32, 32)), Vector3(21, 2, 21), {temperature = 600.0}, 1.0)
	var paced := await await_chem(10.0, func() -> bool: return cp.get_chem_max_remesh() > 0)
	check(paced, "chemistry: the melt batch queued its chunk remeshes")
	check(cp.get_chem_max_remesh() > 0 and cp.get_chem_max_remesh() <= 8,
			"chemistry: at most 8 chunks remesh a frame (max %d)" % cp.get_chem_max_remesh())
	cp.free()
	cpv.free()

	# Chemistry pauses outside every viewer's chemistry_distance and resumes when one returns. The viewer moves
	# 60 m, past the 20 m chemistry distance but inside the view distance, so the chunk stays loaded.
	var c2 := VoxelWorld.new()
	c2.bounds_size = Vector3i(4, 4, 4)
	c2.cell_size = 0.5
	c2.material_set = wood_set(1)
	root.add_child(c2)
	c2.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3)
	c2.build_box(Transform3D(Basis(), Vector3(16, 3, 16)), Vector3(1, 1, 1), 1)
	var cv2 := VoxelViewer.new()
	cv2.position = Vector3(16, 8, 16)
	root.add_child(cv2)
	c2.add_element_sphere(Vector3(16, 3.8, 16), 0.6, {"temperature": 600.0, "fire_strength": 1.0}, 3.0)
	var lit := await await_chem(5.0, func() -> bool: return c2.get_chemistry(Vector3(16, 3.8, 16)).burning)
	check(lit, "chemistry: the box caught fire")
	cv2.position = Vector3(76, 8, 16) # 60 m away: beyond chemistry_distance, inside view_distance
	await await_seconds(5.0)
	check(c2.get_density(Vector3(16, 3, 16)) >= 0.5, "chemistry: the fire pauses beyond chemistry_distance (density %.2f)" % c2.get_density(Vector3(16, 3, 16)))
	cv2.position = Vector3(16, 8, 16)
	var resumed := await await_chem(15.0, func() -> bool: return c2.get_density(Vector3(16, 3, 16)) < 0.5)
	check(resumed, "chemistry: the fire resumes when the viewer returns (density %.2f)" % c2.get_density(Vector3(16, 3, 16)))
	c2.free()
	cv2.free()

	# Chemistry: a burn that cut into generated ground leaves a crater that survives an unload/reload. Only the
	# edited chunk being saved (or stored) can keep it: the generator alone fills the hole back in.
	var chem_save := "user://dkv_test_chem_save"
	rm_dir(chem_save)
	var c3 := VoxelWorld.new()
	c3.cell_size = 0.5
	var chem_gen3 := DemoTerrainGenerator.new()
	chem_gen3.seed = 3
	c3.generator = chem_gen3
	c3.material_set = wood_set(9)
	c3.save_directory = chem_save
	root.add_child(c3)
	var cv3 := VoxelViewer.new()
	cv3.position = Vector3(0, 40, 0)
	root.add_child(cv3)
	check(await await_ready(c3, area), "chemistry: endless area is ready")
	var g3 := c3.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0)
	var spot3: Vector3 = g3.position - Vector3(0, 0.25, 0)
	cv3.position = g3.position + Vector3(0, 8, 0) # the ground is below the 20 m chemistry distance otherwise
	# A pit dug and filled with wood: build only fills air, so the ground has to be dug first. Burning the block
	# then leaves a crater that only the edited chunk can keep; the generator would fill it back in.
	check(c3.dig_box(Transform3D(Basis(), g3.position), Vector3(2, 2, 2), 255, false).changed, "chemistry: dug a pit at the surface")
	c3.build_box(Transform3D(Basis(), g3.position), Vector3(2, 2, 2), 9)
	var wood3 := c3.raycast(g3.position + Vector3(0, 2.5, 0), Vector3.DOWN, 10.0)
	check(wood3.get("material", -1) == 9, "chemistry: the block is wood (%s)" % wood3)
	c3.add_element_sphere(g3.position, 1.0, {"temperature": 600.0, "fire_strength": 1.0}, 3.0)
	var burnt3 := await await_chem(20.0, func() -> bool: return c3.get_density(spot3) < 0.5)
	check(burnt3, "chemistry: the block burned a hole into the ground (density %.2f)" % c3.get_density(spot3))
	cv3.position = Vector3(600, 40, 0)
	for i in 900:
		await process_frame
		if c3.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0).is_empty():
			break
	cv3.position = Vector3(0, 40, 0)
	check(await await_ready(c3, area), "chemistry: the burned area reloads")
	check(c3.get_density(spot3) < 0.2, "chemistry: the burned hole survives unload (density %.2f)" % c3.get_density(spot3))
	c3.free()
	cv3.free()
	rm_dir(chem_save)

	# Chemistry: chemistry_rate is clamped, so a game cannot busy-loop the tick, cube hash and upload at 100 Hz.
	var cr := VoxelWorld.new()
	root.add_child(cr)
	cr.chemistry_rate = 100.0
	check(is_equal_approx(cr.get_chemistry_rate(), 60.0), "chemistry: chemistry_rate clamps to 60 Hz (%.1f)" % cr.get_chemistry_rate())
	cr.free()

	# Chemistry anti-goal: wetting or warming a voxel never remeshes. The element changes state (proved by
	# get_chemistry) but adds no pending jobs and moves no triangle.
	var c15 := VoxelWorld.new()
	c15.bounds_size = Vector3i(4, 4, 4)
	c15.cell_size = 0.5
	root.add_child(c15)
	c15.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3) # inert stone slab, top y = 2
	var cv15 := VoxelViewer.new()
	cv15.position = Vector3(16, 8, 16)
	root.add_child(cv15)
	check(await await_ready(c15, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "chemistry: the wet/warm slab is ready")
	await await_idle(c15)
	var before15 := c15.get_stats()
	var spot15 := Vector3(16, 1.8, 16)
	c15.add_element_sphere(spot15, 3.0, {wetness = 1.0, temperature = 60.0}, 2.0)
	var state15 := await await_chem(3.0, func() -> bool:
		var q: Dictionary = c15.get_chemistry(spot15)
		return q.wetness > 0.3 and q.temperature > 30.0)
	check(state15, "chemistry: the slab got wet and warm")
	await await_idle(c15)
	var after15 := c15.get_stats()
	check(c15.get_pending_count() == 0, "chemistry: wet/warm state queued no remesh or collision (%d)" % c15.get_pending_count())
	check(after15.meshes == before15.meshes and after15.triangles == before15.triangles,
			"chemistry: wet/warm state remeshed a chunk (%d -> %d meshes, %d -> %d tris)" % [before15.meshes, after15.meshes, before15.triangles, after15.triangles])
	c15.free()
	cv15.free()

	# Chemistry Review Focus 4: a material set with no chemistry properties stays inert. The element heats one
	# cell, nothing transitions, an untouched cell reads ambient, and the heat relaxes (0.05/s, the field's own
	# rate) once the element expires. Half its peak needs ln(2)/0.05 = 13.9 s of sim time, more than 600 frames.
	var c4 := VoxelWorld.new()
	c4.bounds_size = Vector3i(4, 4, 4)
	c4.cell_size = 0.5
	root.add_child(c4) # no material set at all: every chemistry property is the inert default
	c4.build_box(Transform3D(Basis(), Vector3(16, 2, 16)), Vector3(10, 2, 10), 3) # stone slab, top face y = 4
	var cv4 := VoxelViewer.new()
	cv4.position = Vector3(16, 10, 16)
	root.add_child(cv4)
	var inert_edits := 0
	c4.terrain_edited.connect(func(_aabb: AABB, result: Dictionary) -> void:
		if result.get("chemistry", false):
			inert_edits += 1)
	var hot := Vector3(16, 3.75, 16)
	c4.add_element_sphere(hot, 0.6, {"temperature": 600.0}, 2.0)
	var peak := -1e9
	var t4 := 0.0
	var end4 := Time.get_ticks_msec() + 10000 # the brief's 600 frames at 60 fps
	while Time.get_ticks_msec() < end4:
		await process_frame
		t4 = c4.get_chemistry(hot).temperature
		peak = maxf(peak, t4)
	var ambient: float = c4.ambient_temperature
	var untouched: float = c4.get_chemistry(hot + Vector3(4, 0, 0)).temperature
	var cooled := (peak - t4) / maxf(1.0, peak - ambient)
	print("  ..  inert: peak %.1f C, after 600 frames %.1f C (%.0f %% of the rise gone)" % [peak, t4, cooled * 100.0])
	check(inert_edits == 0, "chemistry: an inert material set edits no terrain")
	check(absf(untouched - ambient) < 1.0, "chemistry: an untouched cell reads ambient (%.1f C, want %.1f)" % [untouched, ambient])
	check(cooled > 0.2, "chemistry: the heated cell relaxes back (%.1f -> %.1f C)" % [peak, t4])

	# Chemistry Review Focus 5: bad element input. An unknown field name is reported and ignored; a lifetime
	# of zero is rejected outright.
	var e5: int = c4.add_element_sphere(hot, 1.0, {"nonsense": 1.0}, 1.0)
	check(e5 >= 0, "chemistry: an unknown field name is ignored and the element is added (id %d)" % e5)
	check(c4.add_element_sphere(hot, 1.0, {"temperature": 600.0}, 0.0) == -1, "chemistry: a zero lifetime is rejected")
	c4.remove_element(e5)
	c4.free()
	cv4.free()

	# Chemistry: a rotated element box warms the half its transform names, not the transposed one. The box is long
	# in local X (half 3) and thin in local Z (half 0.5), turned 45 deg about Y, so the point 2 m along the rotated
	# X is inside it and the point 2 m along the rotated Z is outside; a transpose swaps those two axes.
	var c7 := VoxelWorld.new()
	c7.bounds_size = Vector3i(6, 4, 6)
	c7.cell_size = 0.5
	root.add_child(c7)
	c7.build_box(Transform3D(Basis(), Vector3(24, 2, 24)), Vector3(16, 2, 16), 3) # stone slab, top face y = 4
	var cv7 := VoxelViewer.new()
	cv7.position = Vector3(24, 10, 24)
	root.add_child(cv7)
	var mid7 := Vector3(24, 3.5, 24)
	var rot7 := Basis(Vector3.UP, PI / 4.0)
	c7.add_element_box(Transform3D(rot7, mid7), Vector3(3, 0.5, 0.5), {"temperature": 600.0}, 10.0)
	var along_x7 := mid7 + rot7.x * 2.0
	var along_z7 := mid7 + rot7.z * 2.0
	var warmed7 := await await_chem(4.0, func() -> bool: return c7.get_chemistry(along_x7).temperature > 200.0)
	check(warmed7, "chemistry: the rotated box warms along its long axis (%.0f C)" % c7.get_chemistry(along_x7).temperature)
	check(c7.get_chemistry(along_z7).temperature < 100.0, "chemistry: and not along its thin axis (%.0f C)" % c7.get_chemistry(along_z7).temperature)
	c7.free()
	cv7.free()

	# Chemistry Review Focus 2: reset() mid-fire joins the chemistry thread, starts a fresh Sim, and no
	# transition or element from the old world lands in the new one.
	var c6 := VoxelWorld.new()
	c6.cell_size = 0.5
	var chem_gen6 := DemoTerrainGenerator.new()
	chem_gen6.seed = 3
	c6.generator = chem_gen6
	c6.material_set = wood_set(9)
	root.add_child(c6)
	var cv6 := VoxelViewer.new()
	cv6.position = Vector3(0, 40, 0)
	root.add_child(cv6)
	check(await await_ready(c6, area), "chemistry: reset area is ready")
	var g6 := c6.raycast(Vector3(0, 63, 0), Vector3.DOWN, 80.0)
	var spot6: Vector3 = g6.position - Vector3(0, 0.25, 0)
	cv6.position = g6.position + Vector3(0, 8, 0)
	var before6 := c6.get_density(spot6)
	c6.dig_box(Transform3D(Basis(), g6.position), Vector3(2, 2, 2), 255, false)
	c6.build_box(Transform3D(Basis(), g6.position), Vector3(2, 2, 2), 9)
	c6.add_element_sphere(g6.position, 1.0, {"temperature": 600.0, "fire_strength": 1.0}, 3.0)
	var chem6 := 0
	c6.terrain_edited.connect(func(_aabb: AABB, result: Dictionary) -> void:
		if result.get("chemistry", false):
			chem6 += 1)
	for i in 5:
		await process_frame
	c6.reset()
	var edits_at_reset := chem6
	check(await await_ready(c6, area), "chemistry: reset area reloads")
	# A leaked element op has the 3 s of its lifetime left, and pulls the cells at its centre toward 600 C within a
	# tick, so poll past its life instead of waiting for an edit that could not arrive yet.
	var leak6 := 0.0
	var burning6 := false
	var leak_end6 := Time.get_ticks_msec() + 2000
	while Time.get_ticks_msec() < leak_end6:
		await process_frame
		var q6: Dictionary = c6.get_chemistry(spot6)
		leak6 = maxf(leak6, absf(q6.temperature - c6.ambient_temperature))
		burning6 = burning6 or q6.burning
	check(leak6 < 1.0 and not burning6, "chemistry: no old-generation element lands after reset (max +%.1f C, burning %s)" % [leak6, burning6])
	await await_seconds(5.0)
	check(absf(c6.get_density(spot6) - before6) < 0.05, "chemistry: reset restores the generator's terrain (%.2f, want %.2f)" % [c6.get_density(spot6), before6])
	check(chem6 == edits_at_reset, "chemistry: no chemistry edit lands after reset (%d -> %d)" % [edits_at_reset, chem6])
	c6.free()
	cv6.free()

	# Chemistry: with two viewers the snapshot cube follows the one nearest the world origin, not the first one
	# added. A 7 m cube (chemistry_distance 3) around the first viewer cannot see an element at the second.
	var c8 := VoxelWorld.new()
	c8.bounds_size = Vector3i(6, 4, 6)
	c8.cell_size = 0.5
	root.add_child(c8)
	c8.build_box(Transform3D(Basis(), Vector3(24, 2, 24)), Vector3(20, 2, 16), 3)
	var far8 := VoxelViewer.new() # added first, so it is the cube's centre if the first viewer wins
	far8.position = Vector3(40, 5, 24)
	far8.chemistry_distance = 3.0
	root.add_child(far8)
	var near8 := VoxelViewer.new()
	near8.position = Vector3(10, 5, 24)
	near8.chemistry_distance = 3.0
	root.add_child(near8)
	var hot8 := Vector3(10, 3.5, 24)
	c8.add_element_sphere(hot8, 0.6, {"temperature": 600.0}, 10.0)
	var warmed8 := await await_chem(4.0, func() -> bool: return c8.get_chemistry(hot8).temperature > 200.0)
	check(warmed8, "chemistry: the snapshot cube follows the nearest viewer (%.0f C)" % c8.get_chemistry(hot8).temperature)
	c8.free()
	far8.free()
	near8.free()

	# Chemistry Task 8: the snapshot uploads as one RGBA8 3D texture, sized by the largest chemistry_distance
	# across the viewers (not the nearest viewer's), so a far zone's cube is not clipped. The dummy headless
	# renderer may not keep the image data; when it does, the heated cell's red channel is decoded too.
	var c14 := VoxelWorld.new()
	c14.bounds_size = Vector3i(4, 4, 4)
	c14.cell_size = 0.5
	root.add_child(c14)
	c14.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3) # ground slab, top y = 2
	var near14 := VoxelViewer.new()
	near14.position = Vector3(16, 4, 16) # close enough to the ground cell to step it
	near14.chemistry_distance = 3.0
	root.add_child(near14)
	var far14 := VoxelViewer.new() # the further viewer holds the larger chemistry distance
	far14.position = Vector3(40, 4, 16)
	far14.chemistry_distance = 8.0
	root.add_child(far14)
	check(await await_ready(c14, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "chemistry: the texture area is ready")
	var hot14 := Vector3(16, 1.8, 16)
	c14.add_element_sphere(hot14, 0.6, {"temperature": 900.0}, 3.0, 20.0)
	var warmed14 := await await_chem(3.0, func() -> bool: return c14.get_chemistry(hot14).temperature > 350.0)
	check(warmed14, "chemistry: the texture cell is heated (%.0f C)" % c14.get_chemistry(hot14).temperature)
	var tex14: Texture3D = c14.get_chemistry_texture()
	var side14: int = mini(128, int(ceil(2.0 * 8.0 / c14.cell_size)) + 2)
	check(tex14 != null and tex14.get_width() == side14 and tex14.get_height() == side14 and tex14.get_depth() == side14,
			"chemistry: one RGBA8 cube sized by the largest chemistry_distance (%s, want %d)" % [tex14, side14])
	if tex14 != null and tex14.get_depth() == side14:
		var slices14: Array = tex14.get_data()
		var can_read14 := slices14.size() == side14 and slices14[0] != null
		print("  ..  chemistry texels %s" % ["readable" if can_read14 else "unreadable (dummy renderer)"])
		if can_read14:
			var lo14 := Vector3i(floori(near14.position.x / c14.cell_size - side14 * 0.5),
					floori(near14.position.y / c14.cell_size - side14 * 0.5),
					floori(near14.position.z / c14.cell_size - side14 * 0.5))
			var cell14 := Vector3i(floori(hot14.x / c14.cell_size), floori(hot14.y / c14.cell_size), floori(hot14.z / c14.cell_size))
			var img14: Image = slices14[cell14.z - lo14.z]
			var r14 := img14.get_pixel(cell14.x - lo14.x, cell14.y - lo14.y).r * 255.0
			check(r14 > (300.0 + 64.0) / 4.0, "chemistry: the heated texel's red carries its heat (%.0f, want > %.0f)" % [r14, (300.0 + 64.0) / 4.0])
	c14.free()
	near14.free()
	far14.free()

	# Chemistry Task 7: a torn fragment keeps the fire it was torn from and burns out on its own clock.
	var c9 := VoxelWorld.new()
	c9.bounds_size = Vector3i(4, 4, 4)
	c9.cell_size = 0.5
	c9.material_set = fire_set()
	root.add_child(c9)
	c9.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3) # ground slab, top y = 2
	c9.build_box(Transform3D(Basis(), Vector3(16, 5, 16)), Vector3(2, 2, 0.5), 1) # wooden wall
	var cv9 := VoxelViewer.new()
	cv9.position = Vector3(16, 10, 16)
	root.add_child(cv9)
	check(await await_ready(c9, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "chemistry: the fragment wall is ready")
	c9.add_element_sphere(Vector3(16, 5, 16), 2.0, {"temperature": 600.0, "fire_strength": 1.0}, 5.0)
	var lit9 := await await_chem(10.0, func() -> bool: return c9.get_chemistry(Vector3(16, 5, 16)).burning)
	check(lit9, "chemistry: the wooden wall caught fire")
	var f9: VoxelFragment = c9.tear_sphere(Vector3(16, 5, 16), 1.2, 0)
	check(f9 != null and f9.is_burning(), "chemistry: the torn fragment is burning")
	if f9 != null:
		check(f9.get_temperature() > 250.0, "chemistry: the fragment carries its heat")
		var b9 := Node3D.new()
		b9.position = f9.get_center()
		root.add_child(b9)
		var gone9: Array = []
		c9.fragment_burned_out.connect(func(f: VoxelFragment) -> void: gone9.append(f))
		c9.track_fragment(f9, b9)
		var burned9 := await await_chem(5.0, func() -> bool: return not gone9.is_empty())
		check(burned9 and gone9[0] == f9, "chemistry: the fragment burned out within burn_duration + 2 s")
		b9.free()
	c9.free()
	cv9.free()

	# Chemistry Task 7: a burning fragment's body lights the grass under it within 120 frames (2 s at 60 fps).
	var c10 := VoxelWorld.new()
	c10.bounds_size = Vector3i(4, 4, 4)
	c10.cell_size = 0.5
	c10.material_set = fire_set()
	root.add_child(c10)
	c10.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3)
	c10.build_box(Transform3D(Basis(), Vector3(16, 5, 16)), Vector3(2, 2, 0.5), 1)
	c10.build_box(Transform3D(Basis(), Vector3(8, 3, 16)), Vector3(2, 1, 2), 2) # grass block, top y = 4
	var cv10 := VoxelViewer.new()
	cv10.position = Vector3(16, 10, 16)
	root.add_child(cv10)
	check(await await_ready(c10, AABB(Vector3(4, 0, 8), Vector3(20, 16, 16))), "chemistry: the grass and wall are ready")
	c10.add_element_sphere(Vector3(16, 5, 16), 2.0, {"temperature": 600.0, "fire_strength": 1.0}, 5.0)
	var lit10 := await await_chem(10.0, func() -> bool: return c10.get_chemistry(Vector3(16, 5, 16)).burning)
	check(lit10, "chemistry: the wall for the fragment caught fire")
	var f10: VoxelFragment = c10.tear_sphere(Vector3(16, 5, 16), 1.2, 0)
	check(f10 != null and f10.is_burning(), "chemistry: the fragment for the grass is burning")
	if f10 != null:
		var b10 := Node3D.new()
		b10.position = f10.get_center()
		root.add_child(b10)
		c10.track_fragment(f10, b10)
		b10.position = Vector3(8, 4.3, 16) # move the burning body onto the grass
		var ignited10 := await await_chem(2.0, func() -> bool: return c10.get_chemistry(Vector3(8, 3.75, 16)).burning)
		check(ignited10, "chemistry: the burning fragment ignites the grass under it")
		b10.free()
	c10.free()
	cv10.free()

	# Chemistry Task 7: merging a burning fragment writes its state into the cells it builds, so the wood it
	# is fused into keeps burning.
	var c12 := VoxelWorld.new()
	c12.bounds_size = Vector3i(4, 4, 4)
	c12.cell_size = 0.5
	c12.material_set = fire_set()
	root.add_child(c12)
	c12.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3)
	c12.build_box(Transform3D(Basis(), Vector3(16, 5, 16)), Vector3(2, 2, 0.5), 1)
	c12.build_box(Transform3D(Basis(), Vector3(24, 3, 16)), Vector3(1, 1, 1), 1) # wood to fuse into
	var cv12 := VoxelViewer.new()
	cv12.position = Vector3(16, 10, 16)
	root.add_child(cv12)
	check(await await_ready(c12, AABB(Vector3(8, 0, 8), Vector3(32, 16, 16))), "chemistry: the merge target is ready")
	c12.add_element_sphere(Vector3(16, 5, 16), 2.0, {"temperature": 600.0, "fire_strength": 1.0}, 5.0)
	var lit12 := await await_chem(10.0, func() -> bool: return c12.get_chemistry(Vector3(16, 5, 16)).burning)
	check(lit12, "chemistry: the wall for the merge caught fire")
	var f12: VoxelFragment = c12.tear_sphere(Vector3(16, 5, 16), 1.2, 0)
	check(f12 != null and f12.is_burning(), "chemistry: the fragment for the merge is burning")
	if f12 != null:
		c12.merge_fragment(f12, Transform3D(Basis(), Vector3(24, 3, 16)))
		var spot12 := Vector3(24, 3.25, 16)
		var kept12 := await await_chem(3.0, func() -> bool: return c12.get_chemistry(spot12).burning)
		check(kept12, "chemistry: a merged burning fragment keeps the wood burning")
		# The write is the piece's whole remaining burn, not the share of it a rate-per-tick element hands over:
		# wood burns for 3 s, so a 40 % write would leave the fused wood out after about 1.2 s.
		var t12 := Time.get_ticks_msec()
		var out12 := await await_chem(4.0, func() -> bool: return not c12.get_chemistry(spot12).burning)
		var burned12 := (Time.get_ticks_msec() - t12) / 1000.0
		check(out12 and burned12 > 2.0, "chemistry: the fused wood keeps the piece's whole burn (%.1f s of 3 s)" % burned12)
	c12.free()
	cv12.free()

	# Chemistry Task 7 Review Focus 3: the game frees a fragment's body without calling untrack_fragment.
	# The fragment is dropped quietly: no error, no burned-out signal.
	var c11 := VoxelWorld.new()
	c11.bounds_size = Vector3i(4, 2, 4)
	c11.cell_size = 0.5
	root.add_child(c11)
	c11.build_box(Transform3D(Basis(), Vector3(16, 4, 16)), Vector3(15, 3, 15), 3)
	var cv11 := VoxelViewer.new()
	cv11.position = Vector3(16, 12, 16)
	root.add_child(cv11)
	check(await await_ready(c11, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "chemistry: the freed-body ground is ready")
	var f11: VoxelFragment = c11.tear_sphere(Vector3(16, 6.5, 16), 1.0, 0)
	check(f11 != null, "chemistry: the freed-body fragment was torn")
	if f11 != null:
		var b11 := Node3D.new()
		b11.position = f11.get_center()
		root.add_child(b11)
		var signals11 := 0
		c11.fragment_burned_out.connect(func(_f: VoxelFragment) -> void: signals11 += 1)
		c11.track_fragment(f11, b11)
		b11.queue_free()
		for i in 30:
			await process_frame
		check(not is_instance_valid(b11) and signals11 == 0, "chemistry: a freed body is untracked quietly")
	c11.free()
	cv11.free()

	# Chemistry Task 7 fix: a burned-out handler may reset() the world, which restarts chemistry and drops every
	# track. Two pieces burn out in the same tick, so the report has to be walked as a copy: the reset must not
	# free the ids under the loop, and the second piece must not emit again (its track is gone with the reset).
	var c13 := VoxelWorld.new()
	c13.bounds_size = Vector3i(4, 4, 4)
	c13.cell_size = 0.5
	c13.material_set = fire_set()
	root.add_child(c13)
	c13.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3)
	c13.build_box(Transform3D(Basis(), Vector3(16, 5, 16)), Vector3(2, 2, 0.5), 1)
	var cv13 := VoxelViewer.new()
	cv13.position = Vector3(16, 10, 16)
	root.add_child(cv13)
	check(await await_ready(c13, AABB(Vector3(8, 0, 8), Vector3(16, 16, 16))), "chemistry: the reset-handler wall is ready")
	c13.add_element_sphere(Vector3(16, 5, 16), 2.0, {"temperature": 600.0, "fire_strength": 1.0}, 5.0)
	var lit13 := await await_chem(10.0, func() -> bool:
		return c13.get_chemistry(Vector3(15, 5, 16)).burning and c13.get_chemistry(Vector3(17, 5, 16)).burning)
	check(lit13, "chemistry: the wall for the reset handler caught fire")
	var f13a: VoxelFragment = c13.tear_sphere(Vector3(15, 5, 16), 1.0, 0)
	var f13b: VoxelFragment = c13.tear_sphere(Vector3(17, 5, 16), 1.0, 0)
	check(f13a != null and f13b != null and f13a.is_burning() and f13b.is_burning(), "chemistry: two burning pieces were torn from one wall")
	if f13a != null and f13b != null:
		var b13a := Node3D.new()
		var b13b := Node3D.new()
		b13a.position = f13a.get_center()
		b13b.position = f13b.get_center()
		root.add_child(b13a)
		root.add_child(b13b)
		var gone13: Array = []
		c13.fragment_burned_out.connect(func(f: VoxelFragment) -> void:
			gone13.append(f)
			c13.reset())
		c13.track_fragment(f13a, b13a)
		c13.track_fragment(f13b, b13b)
		var burned13 := await await_chem(6.0, func() -> bool: return not gone13.is_empty())
		await await_seconds(0.5)
		check(burned13 and gone13.size() == 1, "chemistry: a reset in the burned-out handler emits once and does not crash (%d)" % gone13.size())
		b13a.free()
		b13b.free()
	c13.free()
	cv13.free()

	await realtime_chem_checks()
	await thread_reset_checks()
	await fragment_chem_checks()
	await fragment_look_checks()
	await fragment_checks()
	await physical_checks()
	await water_checks()
	await demo_checks()

	print("ALL GODOT TESTS PASSED" if failed == 0 else "FAILED (%d)" % failed)
	quit(1 if failed else 0)


## Piece Chemistry at Scale Task 8: real-time ticks (chem_dt <= 0.2, 8-12 ticks/s after a 2 s main-thread
## block and after chemistry_enabled off 3 s then on) and 2 Hz cube fills (retained between fills, cleared
## at once when disabled, resized at once when chemistry_distance changes).
func realtime_chem_checks() -> void:
	var w := VoxelWorld.new()
	w.bounds_size = Vector3i(4, 2, 4)
	w.cell_size = 0.5
	w.material_set = slow_fire_set()
	root.add_child(w)
	w.build_box(Transform3D(Basis(), Vector3(16, 1, 16)), Vector3(14, 1, 14), 3)
	w.build_box(Transform3D(Basis(), Vector3(16, 4, 16)), Vector3(1.5, 1, 1.5), 1)
	var cv := VoxelViewer.new()
	cv.position = Vector3(16, 8, 16)
	cv.chemistry_distance = 4.0
	root.add_child(cv)
	check(await await_ready(w, AABB(Vector3(8, 0, 8), Vector3(16, 8, 16))), "chemistry: real-time world ready")
	w.add_element_sphere(Vector3(16, 4, 16), 1.5, {"temperature": 600.0, "fire_strength": 1.0}, 15.0)
	check(await await_chem(4.0, func() -> bool:
		var st := w.get_stats()
		return st.has("chem_dt") and st.chem_dt > 0.0 and w.get_chemistry_texture() != null),
		"chemistry: initial tick and cube landed")
	var st0 := w.get_stats()
	var want_bytes := int(st0.chem_bytes)
	OS.delay_msec(2000)
	await process_frame
	var post := w.get_stats()
	var max_dt: float = post.get("chem_dt", 999.0)
	var min_bytes: int = int(post.chem_bytes)
	var prev_tick: float = post.chem_tick_ms
	var prev_dt: float = post.get("chem_dt", -1.0)
	var ticks := 0
	var until := Time.get_ticks_msec() + 1000
	while Time.get_ticks_msec() < until:
		await process_frame
		var s := w.get_stats()
		var dt: float = s.get("chem_dt", 999.0)
		max_dt = maxf(max_dt, dt)
		min_bytes = mini(min_bytes, int(s.chem_bytes))
		if s.chem_tick_ms != prev_tick or dt != prev_dt:
			ticks += 1
			prev_tick = s.chem_tick_ms
			prev_dt = dt
	check(max_dt <= 0.2 + 1e-6, "chemistry: chem_dt never above 0.2 after 2 s block (max %.4f)" % max_dt)
	check(ticks >= 8 and ticks <= 12, "chemistry: 8 to 12 ticks in 1 s after 2 s block (%d)" % ticks)
	check(min_bytes == want_bytes and want_bytes > 0,
			"chemistry: cube kept between 2 Hz fills (%d / %d bytes)" % [min_bytes, want_bytes])

	cv.chemistry_distance = 8.0
	var side_big: int = mini(128, int(ceil(2.0 * 8.0 / w.cell_size)) + 2)
	var resized := await await_chem(0.4, func() -> bool:
		var tx: Texture3D = w.get_chemistry_texture()
		return tx != null and tx.get_width() == side_big)
	check(resized, "chemistry: cube resized promptly on chemistry_distance change (want %d)" % side_big)

	w.chemistry_enabled = false
	await await_seconds(3.0)
	check(w.get_chemistry_texture() == null, "chemistry: empty zones clear the cube when disabled")
	var before_on := w.get_stats()
	prev_tick = before_on.chem_tick_ms
	prev_dt = before_on.get("chem_dt", -1.0)
	var max_dt_on: float = 0.0
	var ticks_on := 0
	w.chemistry_enabled = true
	var until_on := Time.get_ticks_msec() + 1000
	while Time.get_ticks_msec() < until_on:
		await process_frame
		var s := w.get_stats()
		var dt: float = s.get("chem_dt", 999.0)
		max_dt_on = maxf(max_dt_on, dt)
		if s.chem_tick_ms != prev_tick or dt != prev_dt:
			ticks_on += 1
			prev_tick = s.chem_tick_ms
			prev_dt = dt
	check(max_dt_on <= 0.2 + 1e-6, "chemistry: chem_dt never above 0.2 after 3 s off then on (max %.4f)" % max_dt_on)
	check(ticks_on >= 8 and ticks_on <= 12, "chemistry: 8 to 12 ticks in 1 s after re-enabling (%d)" % ticks_on)
	check(w.get_chemistry_texture() != null, "chemistry: cube returns after re-enabling")
	w.free()
	cv.free()
