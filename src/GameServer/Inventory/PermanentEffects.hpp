#pragma once

#include "lib/sqlite3/sqlite3.h"
#include <algorithm>
#include <string>
#include <vector>

namespace PermanentEffects {
// Match the old covering-index order, including ties and repeated effect rows.
inline constexpr char DeviceSql[] =
	"SELECT e.prop_id, e.base_value, e.calc_method_value_id, e.class_res_id, eg.required_skill_id "
	"FROM asm_data_set_device_effect_groups deg "
	"JOIN asm_data_set_effect_groups eg ON eg.effect_group_id = deg.effect_group_id "
	"JOIN asm_data_set_effects e ON e.effect_group_id = deg.effect_group_id "
	"WHERE deg.device_id = ? AND eg.lifetime_sec = 0 "
	"ORDER BY deg.id, eg.id, e.class_res_id, e.base_value, e.calc_method_value_id, e.prop_id, e.id";

// Deduplicate only the lookup. Callers replay the original list to stack mods.
inline sqlite3_stmt* PrepareMods(sqlite3* db, std::vector<int> ids, bool armor) {
	if (!db || ids.empty()) return nullptr;
	std::sort(ids.begin(), ids.end());
	ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
	if (ids.size() > static_cast<size_t>(sqlite3_limit(db, SQLITE_LIMIT_VARIABLE_NUMBER, -1))) return nullptr;
	std::string sql = "SELECT e.effect_group_id, e.prop_id, e.base_value, e.calc_method_value_id";
	if (armor) sql += ", e.class_res_id";
	sql += " FROM asm_data_set_effects e WHERE e.effect_group_id IN (?";
	for (size_t i = 1; i < ids.size(); ++i) sql += ",?";
	sql += ") AND EXISTS (SELECT 1 FROM asm_data_set_effect_groups g "
	       "WHERE g.effect_group_id = e.effect_group_id AND g.lifetime_sec = 0) ORDER BY e.id";
	sqlite3_stmt* stmt = nullptr;
	if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return nullptr;
	for (size_t i = 0; i < ids.size(); ++i) {
		if (sqlite3_bind_int(stmt, static_cast<int>(i + 1), ids[i]) != SQLITE_OK) {
			sqlite3_finalize(stmt);
			return nullptr;
		}
	}
	return stmt;
}
}
