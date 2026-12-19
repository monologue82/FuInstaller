// FuInstaller - tiny JSON parser (enough for GitHub / CNB release metadata)
#pragma once
#include <string>
#include <vector>
#include <utility>

struct JsonValue
{
	enum class Type { Null, Bool, Num, Str, Arr, Obj };
	Type type = Type::Null;
	bool b = false;
	double num = 0;
	std::string str;
	std::vector<JsonValue> arr;
	std::vector<std::pair<std::string, JsonValue>> obj;

	const JsonValue* find(const char* key) const
	{
		if (type != Type::Obj) return nullptr;
		for (const auto& kv : obj) if (kv.first == key) return &kv.second;
		return nullptr;
	}
	std::string getStr(const char* key) const
	{
		const JsonValue* v = find(key);
		return (v && v->type == Type::Str) ? v->str : std::string();
	}
	bool getBool(const char* key, bool def = false) const
	{
		const JsonValue* v = find(key);
		return (v && v->type == Type::Bool) ? v->b : def;
	}
	double getNum(const char* key, double def = 0) const
	{
		const JsonValue* v = find(key);
		return (v && v->type == Type::Num) ? v->num : def;
	}
};

// Returns false on malformed input. Leading UTF-8 BOM is tolerated.
bool JsonParse(const std::string& text, JsonValue& out);
