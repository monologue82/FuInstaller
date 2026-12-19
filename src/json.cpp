// FuInstaller - tiny JSON parser implementation
#include "json.h"
#include <cstdlib>
#include <cstring>

namespace
{
	struct Parser
	{
		const char* p;
		const char* end;
		int depth = 0;

		void ws()
		{
			while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
		}
		bool lit(const char* s)
		{
			size_t n = strlen(s);
			if ((size_t)(end - p) < n || memcmp(p, s, n) != 0) return false;
			p += n;
			return true;
		}
		static void appendUtf8(std::string& out, unsigned cp)
		{
			if (cp < 0x80) out.push_back((char)cp);
			else if (cp < 0x800)
			{
				out.push_back((char)(0xC0 | (cp >> 6)));
				out.push_back((char)(0x80 | (cp & 0x3F)));
			}
			else if (cp < 0x10000)
			{
				out.push_back((char)(0xE0 | (cp >> 12)));
				out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
				out.push_back((char)(0x80 | (cp & 0x3F)));
			}
			else
			{
				out.push_back((char)(0xF0 | (cp >> 18)));
				out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
				out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
				out.push_back((char)(0x80 | (cp & 0x3F)));
			}
		}
		bool hex4(unsigned& cp)
		{
			if (end - p < 4) return false;
			cp = 0;
			for (int i = 0; i < 4; ++i)
			{
				char c = *p++;
				cp <<= 4;
				if (c >= '0' && c <= '9') cp |= (unsigned)(c - '0');
				else if (c >= 'a' && c <= 'f') cp |= (unsigned)(c - 'a' + 10);
				else if (c >= 'A' && c <= 'F') cp |= (unsigned)(c - 'A' + 10);
				else return false;
			}
			return true;
		}
		bool parseString(std::string& out)
		{
			if (p >= end || *p != '"') return false;
			++p;
			while (p < end)
			{
				char c = *p++;
				if (c == '"') return true;
				if (c == '\\')
				{
					if (p >= end) return false;
					char e = *p++;
					switch (e)
					{
					case '"': out.push_back('"'); break;
					case '\\': out.push_back('\\'); break;
					case '/': out.push_back('/'); break;
					case 'b': out.push_back('\b'); break;
					case 'f': out.push_back('\f'); break;
					case 'n': out.push_back('\n'); break;
					case 'r': out.push_back('\r'); break;
					case 't': out.push_back('\t'); break;
					case 'u':
					{
						unsigned cp = 0;
						if (!hex4(cp)) return false;
						if (cp >= 0xD800 && cp <= 0xDBFF && end - p >= 6 && p[0] == '\\' && p[1] == 'u')
						{
							p += 2;
							unsigned lo = 0;
							if (!hex4(lo)) return false;
							if (lo >= 0xDC00 && lo <= 0xDFFF)
								cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
							else return false;
						}
						appendUtf8(out, cp);
						break;
					}
					default: return false;
					}
				}
				else out.push_back(c);
			}
			return false;
		}
		bool parseValue(JsonValue& v)
		{
			if (++depth > 64) return false;
			ws();
			if (p >= end) return false;
			char c = *p;
			bool ok = false;
			if (c == '{')
			{
				++p;
				v.type = JsonValue::Type::Obj;
				ws();
				if (p < end && *p == '}') { ++p; ok = true; }
				else
				{
					ok = true;
					for (;;)
					{
						ws();
						std::string k;
						if (!parseString(k)) { ok = false; break; }
						ws();
						if (p >= end || *p != ':') { ok = false; break; }
						++p;
						JsonValue child;
						if (!parseValue(child)) { ok = false; break; }
						v.obj.emplace_back(std::move(k), std::move(child));
						ws();
						if (p < end && *p == ',') { ++p; continue; }
						if (p < end && *p == '}') { ++p; ok = true; }
						else ok = false;
						break;
					}
				}
			}
			else if (c == '[')
			{
				++p;
				v.type = JsonValue::Type::Arr;
				ws();
				if (p < end && *p == ']') { ++p; ok = true; }
				else
				{
					ok = true;
					for (;;)
					{
						JsonValue child;
						if (!parseValue(child)) { ok = false; break; }
						v.arr.push_back(std::move(child));
						ws();
						if (p < end && *p == ',') { ++p; continue; }
						if (p < end && *p == ']') { ++p; ok = true; }
						else ok = false;
						break;
					}
				}
			}
			else if (c == '"')
			{
				v.type = JsonValue::Type::Str;
				ok = parseString(v.str);
			}
			else if (lit("true")) { v.type = JsonValue::Type::Bool; v.b = true; ok = true; }
			else if (lit("false")) { v.type = JsonValue::Type::Bool; v.b = false; ok = true; }
			else if (lit("null")) { v.type = JsonValue::Type::Null; ok = true; }
			else if (c == '-' || (c >= '0' && c <= '9'))
			{
				char* e = nullptr;
				v.num = strtod(p, &e);
				if (e == p) ok = false;
				else { v.type = JsonValue::Type::Num; p = e; ok = true; }
			}
			--depth;
			return ok;
		}
	};
}

bool JsonParse(const std::string& text, JsonValue& out)
{
	const char* s = text.data();
	const char* e = s + text.size();
	if (text.size() >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) s += 3;
	Parser ps{ s, e };
	ps.ws();
	if (!ps.parseValue(out)) return false;
	ps.ws();
	return ps.p == ps.end;
}
