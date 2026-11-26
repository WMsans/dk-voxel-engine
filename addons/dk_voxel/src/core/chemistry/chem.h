#pragma once

namespace dkv::chem {

struct MaterialProps;
struct World;
class Sim;

struct FieldDef {
	const char *name;
	float relax;                                          // per second, deviation *= exp(-relax*dt)
	float epsilon;                                        // |deviation| below this = at rest
	float (*rest)(const MaterialProps &, const World &);  // nullptr = 0
	float (*conductance)(const MaterialProps &);          // nullptr = does not conduct
};

using RuleFn = void (*)(Sim &, float dt);

struct RuleDef {
	const char *name;
	RuleFn fn;
};

extern const FieldDef *const FIELDS[];  // generated, index = FieldId
extern const RuleDef RULES[];           // generated, file-name order
extern const int RULE_COUNT;

} // namespace dkv::chem

#define DKV_CHEM_FIELD(id, ...) extern const ::dkv::chem::FieldDef chem_field_##id; const ::dkv::chem::FieldDef chem_field_##id{#id, __VA_ARGS__}
#define DKV_CHEM_RULE(id) void chem_rule_##id(::dkv::chem::Sim &sim, float dt)
