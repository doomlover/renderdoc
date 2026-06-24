/******************************************************************************
 * The MIT License (MIT)
 *
 * Copyright (c) 2026 DOH Contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 ******************************************************************************/

#include "renderdoccmd_overdraw.h"
#include "renderdoccmd.h"
#include <app/renderdoc_app.h>
#include <replay/renderdoc_replay.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

// local std::string <-> rdcstr conversion
static rdcstr conv_str(const std::string &s)
{
  return rdcstr(s.c_str(), s.size());
}

static std::string conv_str(const rdcstr &s)
{
  return std::string(s.begin(), s.end());
}

static uint64_t ResourceIdToUint64(const ResourceId &rid)
{
  uint64_t num = 0;
  memcpy(&num, &rid, sizeof(uint64_t));
  return num;
}

static std::string ResourceIdToString(const ResourceId &rid)
{
  uint64_t num = ResourceIdToUint64(rid);
  char buf[64];
  snprintf(buf, sizeof(buf), "ResourceId::%llu", (unsigned long long)num);
  return std::string(buf);
}

static std::string ResourceIdDigitsString(const ResourceId &rid)
{
  uint64_t num = ResourceIdToUint64(rid);
  char buf[64];
  snprintf(buf, sizeof(buf), "%llu", (unsigned long long)num);
  return std::string(buf);
}

// ---------------------------------------------------------------------------
// JSON value model (strict, no comments, no trailing comma)
// ---------------------------------------------------------------------------

enum class JsonType
{
  Null,
  Bool,
  Integer,
  String,
  Array,
  Object
};

struct JsonValue
{
  JsonType type = JsonType::Null;
  bool bool_val = false;
  int64_t int_val = 0;
  std::string str_val;
  std::vector<JsonValue> arr_val;
  // ordered object members
  std::vector<std::string> obj_keys;
  std::vector<JsonValue> obj_vals;

  JsonValue() : type(JsonType::Null) {}
  static JsonValue MakeNull() { return JsonValue(); }
  static JsonValue MakeBool(bool v)
  {
    JsonValue j;
    j.type = JsonType::Bool;
    j.bool_val = v;
    return j;
  }
  static JsonValue MakeInt(int64_t v)
  {
    JsonValue j;
    j.type = JsonType::Integer;
    j.int_val = v;
    return j;
  }
  static JsonValue MakeString(const std::string &v)
  {
    JsonValue j;
    j.type = JsonType::String;
    j.str_val = v;
    return j;
  }
  static JsonValue MakeArray()
  {
    JsonValue j;
    j.type = JsonType::Array;
    return j;
  }
  static JsonValue MakeObject()
  {
    JsonValue j;
    j.type = JsonType::Object;
    return j;
  }

  bool IsNull() const { return type == JsonType::Null; }
  bool IsBool() const { return type == JsonType::Bool; }
  bool IsInt() const { return type == JsonType::Integer; }
  bool IsString() const { return type == JsonType::String; }
  bool IsArray() const { return type == JsonType::Array; }
  bool IsObject() const { return type == JsonType::Object; }

  const JsonValue *Lookup(const char *key) const
  {
    if(type != JsonType::Object)
      return NULL;
    for(size_t i = 0; i < obj_keys.size(); i++)
    {
      if(obj_keys[i] == key)
        return &obj_vals[i];
    }
    return NULL;
  }

  const JsonValue *LookupPath(const char *path) const
  {
    const JsonValue *cur = this;
    std::string p(path);
    size_t pos = 0;
    while(pos < p.size())
    {
      size_t dot = p.find('.', pos);
      std::string seg = (dot == std::string::npos) ? p.substr(pos) : p.substr(pos, dot - pos);
      if(!cur || cur->type != JsonType::Object)
        return NULL;
      const JsonValue *next = NULL;
      for(size_t i = 0; i < cur->obj_keys.size(); i++)
      {
        if(cur->obj_keys[i] == seg)
        {
          next = &cur->obj_vals[i];
          break;
        }
      }
      if(!next)
        return NULL;
      cur = next;
      if(dot == std::string::npos)
        break;
      pos = dot + 1;
    }
    return cur;
  }

  size_t ArraySize() const { return type == JsonType::Array ? arr_val.size() : 0; }

  const JsonValue &operator[](size_t idx) const { return arr_val[idx]; }
};

// ---------------------------------------------------------------------------
// JSON parser
// ---------------------------------------------------------------------------

struct JsonParseError
{
  std::string message;
  size_t offset = 0;
};

struct JsonParser
{
  const char *src;
  size_t len;
  size_t pos;

  JsonParser(const char *s, size_t n) : src(s), len(n), pos(0) {}

  char Peek()
  {
    if(pos >= len)
      return '\0';
    return src[pos];
  }

  char Advance()
  {
    if(pos >= len)
      return '\0';
    return src[pos++];
  }

  void SkipWhitespace()
  {
    while(pos < len && (src[pos] == ' ' || src[pos] == '\t' || src[pos] == '\r' || src[pos] == '\n'))
      pos++;
  }

  void Expect(char c, const char *ctx)
  {
    SkipWhitespace();
    if(pos >= len || src[pos] != c)
    {
      std::string msg = "Expected '";
      msg += c;
      msg += "' ";
      msg += ctx;
      throw JsonParseError{msg, pos};
    }
    pos++;
  }

  JsonValue ParseValue()
  {
    SkipWhitespace();
    if(pos >= len)
      throw JsonParseError{"Unexpected end of JSON", pos};

    char c = src[pos];
    if(c == '"')
      return ParseString();
    if(c == '{')
      return ParseObject();
    if(c == '[')
      return ParseArray();
    if(c == 't' || c == 'f')
      return ParseBool();
    if(c == 'n')
      return ParseNull();
    if(c == '-' || (c >= '0' && c <= '9'))
      return ParseNumber();
    throw JsonParseError{"Unexpected character in JSON", pos};
  }

  JsonValue ParseString()
  {
    Expect('"', "at start of string");
    std::string result;
    while(pos < len)
    {
      char c = src[pos++];
      if(c == '"')
        return JsonValue::MakeString(result);
      if(c == '\\')
      {
        if(pos >= len)
          throw JsonParseError{"Unterminated string escape", pos};
        char e = src[pos++];
        switch(e)
        {
          case '"': result += '"'; break;
          case '\\': result += '\\'; break;
          case '/': result += '/'; break;
          case 'b': result += '\b'; break;
          case 'f': result += '\f'; break;
          case 'n': result += '\n'; break;
          case 'r': result += '\r'; break;
          case 't': result += '\t'; break;
          case 'u':
          {
            // parse 4 hex digits, emit as UTF-8
            if(pos + 4 > len)
              throw JsonParseError{"Incomplete unicode escape", pos};
            unsigned cp = 0;
            for(int i = 0; i < 4; i++)
            {
              char h = src[pos++];
              cp <<= 4;
              if(h >= '0' && h <= '9')
                cp |= (unsigned)(h - '0');
              else if(h >= 'a' && h <= 'f')
                cp |= (unsigned)(h - 'a' + 10);
              else if(h >= 'A' && h <= 'F')
                cp |= (unsigned)(h - 'A' + 10);
              else
                throw JsonParseError{"Invalid hex in unicode escape", pos - 1};
            }
            // Encode codepoint as UTF-8
            if(cp < 0x80)
            {
              result += (char)cp;
            }
            else if(cp < 0x800)
            {
              result += (char)(0xC0 | (cp >> 6));
              result += (char)(0x80 | (cp & 0x3F));
            }
            else
            {
              // surrogate pairs not handled; 3-byte BMP
              result += (char)(0xE0 | (cp >> 12));
              result += (char)(0x80 | ((cp >> 6) & 0x3F));
              result += (char)(0x80 | (cp & 0x3F));
            }
            break;
          }
          default: throw JsonParseError{"Invalid string escape", pos - 1};
        }
      }
      else
      {
        if((unsigned char)c < 0x20)
          throw JsonParseError{"Control character in string", pos - 1};
        result += c;
      }
    }
    throw JsonParseError{"Unterminated string", pos};
  }

  JsonValue ParseNumber()
  {
    size_t start = pos;
    bool isNeg = false;
    if(pos < len && src[pos] == '-')
    {
      isNeg = true;
      pos++;
    }
    if(pos >= len || src[pos] < '0' || src[pos] > '9')
      throw JsonParseError{"Invalid number", pos};

    int64_t val = 0;
    bool hasDigit = false;
    while(pos < len && src[pos] >= '0' && src[pos] <= '9')
    {
      val = val * 10 + (src[pos] - '0');
      hasDigit = true;
      pos++;
    }
    if(!hasDigit)
      throw JsonParseError{"Invalid number", pos};

    // reject floats
    if(pos < len && (src[pos] == '.' || src[pos] == 'e' || src[pos] == 'E'))
      throw JsonParseError{"Floating point numbers not supported", pos};

    if(isNeg)
      throw JsonParseError{"Negative values not supported", pos};

    return JsonValue::MakeInt(val);
  }

  JsonValue ParseBool()
  {
    if(pos + 4 <= len && memcmp(src + pos, "true", 4) == 0)
    {
      pos += 4;
      return JsonValue::MakeBool(true);
    }
    if(pos + 5 <= len && memcmp(src + pos, "false", 5) == 0)
    {
      pos += 5;
      return JsonValue::MakeBool(false);
    }
    throw JsonParseError{"Invalid boolean literal", pos};
  }

  JsonValue ParseNull()
  {
    if(pos + 4 <= len && memcmp(src + pos, "null", 4) == 0)
    {
      pos += 4;
      return JsonValue::MakeNull();
    }
    throw JsonParseError{"Invalid null literal", pos};
  }

  JsonValue ParseArray()
  {
    Expect('[', "at start of array");
    JsonValue arr = JsonValue::MakeArray();
    SkipWhitespace();
    if(pos < len && src[pos] == ']')
    {
      pos++;
      return arr;
    }
    while(true)
    {
      arr.arr_val.push_back(ParseValue());
      SkipWhitespace();
      if(pos < len && src[pos] == ',')
      {
        pos++;
        // reject trailing comma
        SkipWhitespace();
        if(pos < len && src[pos] == ']')
          throw JsonParseError{"Trailing comma in array", pos};
      }
      else
      {
        break;
      }
    }
    Expect(']', "at end of array");
    return arr;
  }

  JsonValue ParseObject()
  {
    Expect('{', "at start of object");
    JsonValue obj = JsonValue::MakeObject();
    SkipWhitespace();
    if(pos < len && src[pos] == '}')
    {
      pos++;
      return obj;
    }
    while(true)
    {
      SkipWhitespace();
      // key must be string
      if(pos >= len || src[pos] != '"')
        throw JsonParseError{"Expected string key in object", pos};
      JsonValue key = ParseString();
      SkipWhitespace();
      Expect(':', "after object key");
      JsonValue val = ParseValue();
      obj.obj_keys.push_back(key.str_val);
      obj.obj_vals.push_back(val);
      SkipWhitespace();
      if(pos < len && src[pos] == ',')
      {
        pos++;
        // reject trailing comma
        SkipWhitespace();
        if(pos < len && src[pos] == '}')
          throw JsonParseError{"Trailing comma in object", pos};
      }
      else
      {
        break;
      }
    }
    Expect('}', "at end of object");
    return obj;
  }
};

static bool ParseJsonFile(const std::string &path, JsonValue &out, std::string &error)
{
  // read file as binary
  std::ifstream ifs(path, std::ios::binary);
  if(!ifs.is_open())
  {
    error = "Cannot open file: " + path;
    return false;
  }
  std::string data((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  ifs.close();

  // strip UTF-8 BOM
  if(data.size() >= 3 && (unsigned char)data[0] == 0xEF && (unsigned char)data[1] == 0xBB &&
     (unsigned char)data[2] == 0xBF)
  {
    data.erase(0, 3);
  }

  try
  {
    JsonParser parser(data.c_str(), data.size());
    out = parser.ParseValue();
    parser.SkipWhitespace();
    if(parser.pos < parser.len)
      throw JsonParseError{"Unexpected data after JSON value", parser.pos};
    return true;
  }
  catch(const JsonParseError &e)
  {
    std::ostringstream oss;
    oss << "JSON parse error at offset " << e.offset << ": " << e.message;
    error = oss.str();
    return false;
  }
}

// ---------------------------------------------------------------------------
// Typed field helpers
// ---------------------------------------------------------------------------

static uint64_t ReadUInt(const JsonValue &root, const char *path)
{
  const JsonValue *v = root.LookupPath(path);
  if(!v)
  {
    std::string msg = "Missing required field: ";
    msg += path;
    throw std::runtime_error(msg);
  }
  if(v->type == JsonType::Integer)
  {
    if(v->int_val < 0)
      throw std::runtime_error(std::string("Negative value not allowed for field: ") + path);
    return (uint64_t)v->int_val;
  }
  if(v->type == JsonType::String)
  {
    // pure digit string
    const std::string &s = v->str_val;
    if(s.empty())
      throw std::runtime_error(std::string("Empty string for integer field: ") + path);
    for(size_t i = 0; i < s.size(); i++)
    {
      if(s[i] < '0' || s[i] > '9')
        throw std::runtime_error(std::string("Non-digit character in integer string field: ") + path);
    }
    uint64_t val = 0;
    for(size_t i = 0; i < s.size(); i++)
      val = val * 10 + (uint64_t)(s[i] - '0');
    return val;
  }
  throw std::runtime_error(std::string("Field is not integer or digit string: ") + path);
}

static std::string ReadString(const JsonValue &root, const char *path)
{
  const JsonValue *v = root.LookupPath(path);
  if(!v)
  {
    std::string msg = "Missing required field: ";
    msg += path;
    throw std::runtime_error(msg);
  }
  if(v->type != JsonType::String)
    throw std::runtime_error(std::string("Field is not a string: ") + path);
  return v->str_val;
}

static std::string ReadStringDefault(const JsonValue &root, const char *path,
                                      const std::string &def)
{
  const JsonValue *v = root.LookupPath(path);
  if(!v)
    return def;
  if(v->type != JsonType::String)
    throw std::runtime_error(std::string("Field is not a string: ") + path);
  return v->str_val;
}

static std::vector<uint32_t> ReadUIntArray2(const JsonValue &root, const char *path)
{
  const JsonValue *v = root.LookupPath(path);
  if(!v)
  {
    std::string msg = "Missing required field: ";
    msg += path;
    throw std::runtime_error(msg);
  }
  if(v->type != JsonType::Array || v->arr_val.size() != 2)
    throw std::runtime_error(std::string("Field must be a 2-element integer array: ") + path);
  std::vector<uint32_t> result(2);
  for(int i = 0; i < 2; i++)
  {
    if(v->arr_val[i].type == JsonType::Integer)
    {
      if(v->arr_val[i].int_val < 0)
        throw std::runtime_error(std::string("Negative value in array: ") + path);
      result[i] = (uint32_t)v->arr_val[i].int_val;
    }
    else
    {
      throw std::runtime_error(std::string("Array element is not integer: ") + path);
    }
  }
  return result;
}

// ---------------------------------------------------------------------------
// Overdraw config structs
// ---------------------------------------------------------------------------

struct EventRange
{
  std::string name;
  uint32_t start = 0;
  uint32_t end = 0;
};

struct OverdrawConfig
{
  std::string metric;
  uint32_t defaultGridW = 0;
  uint32_t defaultGridH = 0;
  uint32_t eventId = 0;
  uint64_t targetResourceIdValue = 0;
  std::string targetNameContains;
  uint32_t targetWidth = 0;
  uint32_t targetHeight = 0;
  std::string formatContains;
  std::vector<EventRange> includeRanges;
  std::vector<EventRange> excludeRanges;
};

static OverdrawConfig ParseConfig(const JsonValue &root)
{
  OverdrawConfig cfg;

  cfg.metric = ReadString(root, "metric");
  if(cfg.metric != "sampled_pixel_history_overdraw")
    throw std::runtime_error("Unsupported metric: " + cfg.metric +
                             ", only sampled_pixel_history_overdraw is supported");

  // sample_grid is default; fast_sample_grid is preferred if present
  {
    const JsonValue *fast = root.LookupPath("fast_sample_grid");
    if(fast)
    {
      auto g = ReadUIntArray2(root, "fast_sample_grid");
      cfg.defaultGridW = g[0];
      cfg.defaultGridH = g[1];
    }
    else
    {
      auto g = ReadUIntArray2(root, "sample_grid");
      cfg.defaultGridW = g[0];
      cfg.defaultGridH = g[1];
    }
  }

  if(cfg.defaultGridW == 0 || cfg.defaultGridH == 0)
    throw std::runtime_error("sample_grid must have non-zero dimensions");

  cfg.eventId = (uint32_t)ReadUInt(root, "target.event_id");

  // resource_id_observed may be string digits or "ResourceId::N"
  {
    std::string rid = ReadString(root, "target.resource_id_observed");
    // strip "ResourceId::" prefix if present
    const char *prefix = "ResourceId::";
    size_t plen = strlen(prefix);
    if(rid.size() > plen && rid.substr(0, plen) == prefix)
      rid = rid.substr(plen);
    // must be pure digits now
    for(size_t i = 0; i < rid.size(); i++)
    {
      if(rid[i] < '0' || rid[i] > '9')
        throw std::runtime_error("target.resource_id_observed must be digits or ResourceId::N: " +
                                 rid);
    }
    if(rid.empty())
      throw std::runtime_error("target.resource_id_observed is empty");
    cfg.targetResourceIdValue = 0;
    for(size_t i = 0; i < rid.size(); i++)
      cfg.targetResourceIdValue = cfg.targetResourceIdValue * 10 + (uint64_t)(rid[i] - '0');
  }

  cfg.targetNameContains = ReadStringDefault(root, "target.texture_name_contains", "");

  {
    auto sz = ReadUIntArray2(root, "target.size");
    cfg.targetWidth = sz[0];
    cfg.targetHeight = sz[1];
  }
  if(cfg.targetWidth == 0 || cfg.targetHeight == 0)
    throw std::runtime_error("target.size must have non-zero dimensions");

  cfg.formatContains = ReadStringDefault(root, "target.format_contains", "");

  // include_ranges (must be non-empty)
  {
    const JsonValue *ir = root.LookupPath("include_ranges");
    if(!ir || ir->type != JsonType::Object || ir->obj_keys.empty())
      throw std::runtime_error("include_ranges must be a non-empty object");
    for(size_t i = 0; i < ir->obj_keys.size(); i++)
    {
      EventRange er;
      er.name = ir->obj_keys[i];
      const JsonValue &arr = ir->obj_vals[i];
      if(arr.type != JsonType::Array || arr.arr_val.size() != 2)
        throw std::runtime_error("include_ranges." + er.name + " must be a 2-element array");
      if(arr.arr_val[0].type != JsonType::Integer || arr.arr_val[1].type != JsonType::Integer)
        throw std::runtime_error("include_ranges." + er.name + " elements must be integers");
      er.start = (uint32_t)arr.arr_val[0].int_val;
      er.end = (uint32_t)arr.arr_val[1].int_val;
      if(er.start > er.end)
        throw std::runtime_error("include_ranges." + er.name + " start > end");
      cfg.includeRanges.push_back(er);
    }
  }

  // exclude_ranges (may be empty)
  {
    const JsonValue *er = root.LookupPath("exclude_ranges");
    if(er && er->type == JsonType::Object)
    {
      for(size_t i = 0; i < er->obj_keys.size(); i++)
      {
        EventRange range;
        range.name = er->obj_keys[i];
        const JsonValue &arr = er->obj_vals[i];
        if(arr.type != JsonType::Array || arr.arr_val.size() != 2)
          throw std::runtime_error("exclude_ranges." + range.name + " must be a 2-element array");
        if(arr.arr_val[0].type != JsonType::Integer || arr.arr_val[1].type != JsonType::Integer)
          throw std::runtime_error("exclude_ranges." + range.name + " elements must be integers");
        range.start = (uint32_t)arr.arr_val[0].int_val;
        range.end = (uint32_t)arr.arr_val[1].int_val;
        if(range.start > range.end)
          throw std::runtime_error("exclude_ranges." + range.name + " start > end");
        cfg.excludeRanges.push_back(range);
      }
    }
  }

  return cfg;
}

// ---------------------------------------------------------------------------
// Worker request
// ---------------------------------------------------------------------------

struct OverdrawRequest
{
  std::string capturePath;
  std::string configPath;
  std::string outputDir;
  uint32_t gridW = 0;
  uint32_t gridH = 0;
  uint32_t rowStart = 0;
  uint32_t rowEnd = 0;
  uint32_t partId = 0;
};

// ---------------------------------------------------------------------------
// CSV escaping
// ---------------------------------------------------------------------------

static std::string CsvEscape(const std::string &s)
{
  bool needQuote = false;
  for(size_t i = 0; i < s.size(); i++)
  {
    char c = s[i];
    if(c == ',' || c == '"' || c == '\r' || c == '\n')
    {
      needQuote = true;
      break;
    }
  }
  if(!needQuote)
    return s;
  std::string out;
  out += '"';
  for(size_t i = 0; i < s.size(); i++)
  {
    if(s[i] == '"')
      out += '"';
    out += s[i];
  }
  out += '"';
  return out;
}

// ---------------------------------------------------------------------------
// JSON string escaping
// ---------------------------------------------------------------------------

static std::string JsonEscape(const std::string &s)
{
  std::string out;
  for(size_t i = 0; i < s.size(); i++)
  {
    char c = s[i];
    switch(c)
    {
      case '\\': out += "\\\\"; break;
      case '"': out += "\\\""; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if((unsigned char)c < 0x20)
        {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", (unsigned char)c);
          out += buf;
        }
        else
        {
          out += c;
        }
        break;
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// File I/O helpers
// ---------------------------------------------------------------------------

static bool WriteFileContent(const std::string &path, const std::string &content)
{
  FILE *f = fopen(path.c_str(), "wb");
  if(!f)
    return false;
  size_t written = fwrite(content.c_str(), 1, content.size(), f);
  fclose(f);
  return written == content.size();
}

static bool ReadFileBytes(const std::string &path, std::string &out)
{
  FILE *f = fopen(path.c_str(), "rb");
  if(!f)
    return false;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if(sz < 0)
  {
    fclose(f);
    return false;
  }
  out.resize((size_t)sz);
  size_t rd = fread(&out[0], 1, (size_t)sz, f);
  fclose(f);
  return rd == (size_t)sz;
}

// ---------------------------------------------------------------------------
// Minimal SHA-256 (FIPS 180-4). Public-domain style implementation.
// Used only for config_sha256 traceability in the summary output.
// ---------------------------------------------------------------------------

struct Sha256Ctx
{
  uint32_t state[8];
  uint64_t bitlen;
  uint8_t data[64];
  uint32_t datalen;
};

static const uint32_t SHA256_K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

static void Sha256Transform(Sha256Ctx &ctx, const uint8_t *data)
{
  uint32_t a, b, c, d, e, f, g, h, t1, t2, m[64];
  for(int i = 0; i < 16; i++)
    m[i] = (uint32_t)data[i * 4] << 24 | (uint32_t)data[i * 4 + 1] << 16 |
           (uint32_t)data[i * 4 + 2] << 8 | (uint32_t)data[i * 4 + 3];
  for(int i = 16; i < 64; i++)
  {
    uint32_t s0 = rotr(m[i - 15], 7) ^ rotr(m[i - 15], 18) ^ (m[i - 15] >> 3);
    uint32_t s1 = rotr(m[i - 2], 17) ^ rotr(m[i - 2], 19) ^ (m[i - 2] >> 10);
    m[i] = m[i - 16] + s0 + m[i - 7] + s1;
  }
  a = ctx.state[0]; b = ctx.state[1]; c = ctx.state[2]; d = ctx.state[3];
  e = ctx.state[4]; f = ctx.state[5]; g = ctx.state[6]; h = ctx.state[7];
  for(int i = 0; i < 64; i++)
  {
    uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
    uint32_t ch = (e & f) ^ (~e & g);
    t1 = h + S1 + ch + SHA256_K[i] + m[i];
    uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    t2 = S0 + maj;
    h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
  }
  ctx.state[0] += a; ctx.state[1] += b; ctx.state[2] += c; ctx.state[3] += d;
  ctx.state[4] += e; ctx.state[5] += f; ctx.state[6] += g; ctx.state[7] += h;
}

static void Sha256Init(Sha256Ctx &ctx)
{
  ctx.datalen = 0;
  ctx.bitlen = 0;
  ctx.state[0] = 0x6a09e667; ctx.state[1] = 0xbb67ae85;
  ctx.state[2] = 0x3c6ef372; ctx.state[3] = 0xa54ff53a;
  ctx.state[4] = 0x510e527f; ctx.state[5] = 0x9b05688c;
  ctx.state[6] = 0x1f83d9ab; ctx.state[7] = 0x5be0cd19;
}

static void Sha256Update(Sha256Ctx &ctx, const uint8_t *data, size_t len)
{
  for(size_t i = 0; i < len; i++)
  {
    ctx.data[ctx.datalen++] = data[i];
    if(ctx.datalen == 64)
    {
      Sha256Transform(ctx, ctx.data);
      ctx.bitlen += 512;
      ctx.datalen = 0;
    }
  }
}

static void Sha256Final(Sha256Ctx &ctx, uint8_t hash[32])
{
  uint32_t i = ctx.datalen;
  // Pad
  if(ctx.datalen < 56)
  {
    ctx.data[i++] = 0x80;
    while(i < 56)
      ctx.data[i++] = 0;
  }
  else
  {
    ctx.data[i++] = 0x80;
    while(i < 64)
      ctx.data[i++] = 0;
    Sha256Transform(ctx, ctx.data);
    memset(ctx.data, 0, 56);
  }
  ctx.bitlen += (uint64_t)ctx.datalen * 8;
  ctx.data[63] = (uint8_t)(ctx.bitlen);
  ctx.data[62] = (uint8_t)(ctx.bitlen >> 8);
  ctx.data[61] = (uint8_t)(ctx.bitlen >> 16);
  ctx.data[60] = (uint8_t)(ctx.bitlen >> 24);
  ctx.data[59] = (uint8_t)(ctx.bitlen >> 32);
  ctx.data[58] = (uint8_t)(ctx.bitlen >> 40);
  ctx.data[57] = (uint8_t)(ctx.bitlen >> 48);
  ctx.data[56] = (uint8_t)(ctx.bitlen >> 56);
  Sha256Transform(ctx, ctx.data);
  for(i = 0; i < 4; i++)
  {
    for(int j = 0; j < 8; j++)
      hash[j * 4 + i] = (uint8_t)((ctx.state[j] >> (24 - i * 8)) & 0xff);
  }
}

static std::string Sha256Hex(const std::string &data)
{
  Sha256Ctx ctx;
  Sha256Init(ctx);
  Sha256Update(ctx, (const uint8_t *)data.data(), data.size());
  uint8_t hash[32];
  Sha256Final(ctx, hash);
  static const char hex[] = "0123456789abcdef";
  std::string out(64, '0');
  for(int i = 0; i < 32; i++)
  {
    out[i * 2] = hex[hash[i] >> 4];
    out[i * 2 + 1] = hex[hash[i] & 0xf];
  }
  return out;
}

static std::string FileBasename(const std::string &path)
{
  size_t slash = path.find_last_of("/\\");
  if(slash == std::string::npos)
    return path;
  return path.substr(slash + 1);
}

// ---------------------------------------------------------------------------
// Pixel center calculation
// ---------------------------------------------------------------------------

static uint32_t PixelCenter(uint32_t index, uint32_t targetSize, uint32_t sampleSize)
{
  return (uint32_t)floor((double(index) + 0.5) * double(targetSize) / double(sampleSize));
}

// ---------------------------------------------------------------------------
// Event classifier
// ---------------------------------------------------------------------------

struct SampleResult
{
  uint32_t sampleX = 0;
  uint32_t sampleY = 0;
  uint32_t pixelX = 0;
  uint32_t pixelY = 0;
  uint32_t historyCountRaw = 0;
  uint32_t visibleModifications = 0;
  std::vector<uint32_t> stageCounts;    // one per includeRanges entry
  uint32_t excludedVisibleModifications = 0;
  uint32_t unclassifiedVisibleModifications = 0;
  uint32_t ignoredVisibleModifications = 0;
  // event detail for JSONL
  struct EventDetail
  {
    uint32_t eventId = 0;
    int stageIndex = -1;    // index into includeRanges, or -1 if excluded/unclassified
  };
  std::vector<EventDetail> eventDetails;
};

static void ClassifyPixelHistory(const rdcarray<PixelModification> &history,
                                  const OverdrawConfig &cfg, SampleResult &result)
{
  result.stageCounts.assign(cfg.includeRanges.size(), 0);
  result.eventDetails.clear();
  result.historyCountRaw = (uint32_t)history.size();
  result.visibleModifications = 0;
  result.excludedVisibleModifications = 0;
  result.unclassifiedVisibleModifications = 0;
  result.ignoredVisibleModifications = 0;

  for(uint32_t i = 0; i < (uint32_t)history.size(); i++)
  {
    const PixelModification &mod = history[i];
    if(!mod.Passed())
      continue;

    uint32_t eid = mod.eventId;

    // check exclude ranges first (priority)
    bool excluded = false;
    for(size_t e = 0; e < cfg.excludeRanges.size(); e++)
    {
      if(eid >= cfg.excludeRanges[e].start && eid <= cfg.excludeRanges[e].end)
      {
        excluded = true;
        break;
      }
    }
    if(excluded)
    {
      result.excludedVisibleModifications++;
      result.ignoredVisibleModifications++;
      SampleResult::EventDetail det;
      det.eventId = eid;
      det.stageIndex = -1;
      result.eventDetails.push_back(det);
      continue;
    }

    // check include ranges (first match in config order)
    int matchedStage = -1;
    for(size_t s = 0; s < cfg.includeRanges.size(); s++)
    {
      if(eid >= cfg.includeRanges[s].start && eid <= cfg.includeRanges[s].end)
      {
        matchedStage = (int)s;
        break;
      }
    }

    if(matchedStage >= 0)
    {
      result.stageCounts[matchedStage]++;
      result.visibleModifications++;
      SampleResult::EventDetail det;
      det.eventId = eid;
      det.stageIndex = matchedStage;
      result.eventDetails.push_back(det);
    }
    else
    {
      result.unclassifiedVisibleModifications++;
      result.ignoredVisibleModifications++;
      SampleResult::EventDetail det;
      det.eventId = eid;
      det.stageIndex = -1;
      result.eventDetails.push_back(det);
    }
  }
}

// ---------------------------------------------------------------------------
// Nearest-rank percentile
// ---------------------------------------------------------------------------

static uint32_t NearestRankPercentile(std::vector<uint32_t> &sorted, double percentile)
{
  if(sorted.empty())
    return 0;
  size_t n = sorted.size();
  size_t rank = (size_t)ceil((percentile / 100.0) * (double)n);
  if(rank < 1)
    rank = 1;
  if(rank > n)
    rank = n;
  return sorted[rank - 1];
}

// ---------------------------------------------------------------------------
// Timestamp helpers
// ---------------------------------------------------------------------------

static std::string FormatTimestamp(time_t t)
{
  struct tm tm_buf;
#ifdef _WIN32
  localtime_s(&tm_buf, &t);
#else
  localtime_r(&t, &tm_buf);
#endif
  char buf[64];
  strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S%z", &tm_buf);
  return std::string(buf);
}

// ---------------------------------------------------------------------------
// Status writer
// ---------------------------------------------------------------------------

static void WriteStatusFile(const std::string &outputDir, uint32_t partId, bool success,
                             const std::string &failedStep, const std::string &errorMsg,
                             uint32_t rowStart, uint32_t rowEnd, uint32_t sampleCount,
                             const std::string &startedAt, const std::string &finishedAt,
                             uint64_t elapsedMs)
{
  std::ostringstream oss;
  oss << "{\n";
  oss << "  \"status\": \"" << (success ? "success" : "failed") << "\",\n";
  oss << "  \"part_id\": " << partId << ",\n";
  oss << "  \"row_start\": " << rowStart << ",\n";
  oss << "  \"row_end\": " << rowEnd << ",\n";
  if(success)
  {
    oss << "  \"sample_count\": " << sampleCount << ",\n";
  }
  else
  {
    oss << "  \"failed_step\": \"" << JsonEscape(failedStep) << "\",\n";
    oss << "  \"error\": \"" << JsonEscape(errorMsg) << "\",\n";
  }
  oss << "  \"started_at\": \"" << JsonEscape(startedAt) << "\",\n";
  oss << "  \"finished_at\": \"" << JsonEscape(finishedAt) << "\",\n";
  oss << "  \"elapsed_ms\": " << elapsedMs << "\n";
  oss << "}\n";

  char fname[64];
  snprintf(fname, sizeof(fname), "status.part-%u.json", partId);
  std::string path = outputDir + "\\" + fname;
  WriteFileContent(path, oss.str());
}

// ---------------------------------------------------------------------------
// OverdrawSampleCommand
// ---------------------------------------------------------------------------

struct OverdrawSampleCommand : public Command
{
private:
  // CLI fields
  std::string requestPath;
  std::string capturePath;
  std::string configPath;
  std::string gridStr;
  std::string rowsStr;
  std::string rowStartStr;
  std::string rowEndStr;
  std::string partIdStr;
  std::string outputDir;
  bool useRequestFile = false;

public:
  OverdrawSampleCommand() : Command() {}

  virtual void AddOptions(cmdline::parser &parser)
  {
    parser.add<std::string>("request", 0,
                            "Path to request JSON file (mutually exclusive with explicit fields)",
                            false);
    parser.add<std::string>("capture", 0, "Path to the .rdc capture file", false);
    parser.add<std::string>("config", 0,
                            "Path to the overdraw config JSON file (e.g. "
                            "overdraw_ui_transparent_effect.config.json)",
                            false);
    parser.add<std::string>("grid", 0,
                            "Sample grid as WIDTHxHEIGHT or WIDTH,HEIGHT (e.g. 128x72)", false);
    parser.add<std::string>("rows", 0,
                            "Row range as start,end in sample-grid rows (e.g. 0,8)", false);
    parser.add<std::string>("row-start", 0, "Row start (alternative to --rows)", false);
    parser.add<std::string>("row-end", 0, "Row end (alternative to --rows)", false);
    parser.add<std::string>("part-id", 0, "Part identifier for output file naming (default: 0)",
                            false);
    parser.add<std::string>("output-dir", 0, "Output directory for part files (required)", false);
    parser.stop_at_rest(true);
  }

  virtual const char *Description()
  {
    return "Sample PixelHistory overdraw for a row slice of a sample grid (headless worker).";
  }
  virtual bool IsInternalOnly() { return false; }
  virtual bool IsCaptureCommand() { return false; }
  virtual bool HandlesUsageManually() { return false; }

  virtual bool Parse(cmdline::parser &parser, GlobalEnvironment &)
  {
    if(parser.exist("request"))
    {
      requestPath = parser.get<std::string>("request");
      useRequestFile = true;

      // check no explicit worker fields mixed
      if(parser.exist("capture") || parser.exist("config") || parser.exist("grid") ||
         parser.exist("rows") || parser.exist("row-start") || parser.exist("row-end") ||
         parser.exist("part-id") || parser.exist("output-dir"))
      {
        std::cerr << "Error: --request may not be mixed with explicit worker fields." << std::endl;
        return false;
      }
    }
    else
    {
      capturePath = parser.get<std::string>("capture");
      configPath = parser.get<std::string>("config");
      if(parser.exist("grid"))
        gridStr = parser.get<std::string>("grid");
      if(parser.exist("rows"))
        rowsStr = parser.get<std::string>("rows");
      if(parser.exist("row-start"))
        rowStartStr = parser.get<std::string>("row-start");
      if(parser.exist("row-end"))
        rowEndStr = parser.get<std::string>("row-end");
      if(parser.exist("part-id"))
        partIdStr = parser.get<std::string>("part-id");
      if(parser.exist("output-dir"))
        outputDir = parser.get<std::string>("output-dir");
    }

    return true;
  }

  virtual int Execute(const CaptureOptions &)
  {
    time_t startedTime = time(NULL);
    std::string startedAt = FormatTimestamp(startedTime);

    OverdrawRequest req;
    OverdrawConfig cfg;

    // ---- Step 1: Load config and resolve request ----
    if(useRequestFile)
    {
      if(!ResolveRequestFile(req, cfg))
        return 1;
    }
    else
    {
      if(!ResolveCLIFields(req, cfg))
        return 1;
    }

    // ---- Step 2: Validate request ----
    try
    {
    if(req.gridW == 0 || req.gridH == 0)
    {
      std::cerr << "Error: grid dimensions must be non-zero." << std::endl;
      return 1;
    }
    uint64_t totalSamples = (uint64_t)req.gridW * (uint64_t)req.gridH;
    if(totalSamples > 262144)
    {
      std::cerr << "Error: grid sample count " << totalSamples << " exceeds limit 262144."
                << std::endl;
      return 1;
    }
    if(req.rowStart >= req.rowEnd || req.rowEnd > req.gridH)
    {
      std::cerr << "Error: invalid row range [" << req.rowStart << "," << req.rowEnd
                << ") for grid height " << req.gridH << "." << std::endl;
      return 1;
    }
    if(req.capturePath.empty())
    {
      std::cerr << "Error: capture path is required." << std::endl;
      return 1;
    }
    if(req.configPath.empty())
    {
      std::cerr << "Error: config path is required." << std::endl;
      return 1;
    }
    if(req.outputDir.empty())
    {
      std::cerr << "Error: output-dir is required." << std::endl;
      return 1;
    }

    // ---- Create output dir ----
    {
#ifdef _WIN32
      // recursive directory creation on Windows
      std::string cmd = "if not exist \"" + req.outputDir + "\" mkdir \"" + req.outputDir + "\"";
      // Use system() for simple directory creation, or manually create
      // Safer: iterate and create
      std::string pathSoFar;
      for(size_t i = 0; i < req.outputDir.size(); i++)
      {
        pathSoFar += req.outputDir[i];
        if(req.outputDir[i] == '\\' || req.outputDir[i] == '/')
        {
          CreateDirectoryA(pathSoFar.c_str(), NULL);
        }
      }
      CreateDirectoryA(req.outputDir.c_str(), NULL);
#endif
    }

    // ---- Step 3: Open capture ----
    ICaptureFile *file = RENDERDOC_OpenCaptureFile();
    ResultDetails res = file->OpenFile(conv_str(req.capturePath), "rdc", NULL);
    if(res.code != ResultCode::Succeeded)
    {
      std::cerr << "Error: Couldn't open capture '" << req.capturePath << "': "
                << conv_str(res.Message()) << std::endl;
      file->Shutdown();

      time_t finishedTime = time(NULL);
      WriteStatusFile(req.outputDir, req.partId, false, "open_capture",
                      "Cannot open capture file: " + req.capturePath, req.rowStart, req.rowEnd, 0,
                      startedAt, FormatTimestamp(finishedTime),
                      (uint64_t)(finishedTime - startedTime) * 1000);
      return 1;
    }

    IReplayController *renderer = NULL;
    ResultDetails openRes = {};
    rdctie(openRes, renderer) = file->OpenCapture(ReplayOptions(), NULL);
    file->Shutdown();

    if(!openRes.OK())
    {
      std::cerr << "Error: Couldn't open capture for replay '" << req.capturePath
                << "': " << conv_str(openRes.Message()) << std::endl;

      time_t finishedTime = time(NULL);
      WriteStatusFile(req.outputDir, req.partId, false, "open_capture_replay",
                      conv_str(openRes.Message()), req.rowStart, req.rowEnd, 0, startedAt,
                      FormatTimestamp(finishedTime),
                      (uint64_t)(finishedTime - startedTime) * 1000);
      return 1;
    }

    // ---- Step 4: Locate and validate target texture ----
    ResourceId targetId;
    TextureDescription targetTex;
    std::string targetResName;
    {
      // construct ResourceId from numeric value
      // ResourceId is a wrapped uint64_t in RenderDoc
      targetId = ResourceId();
      // Need to find the texture by numeric ID
      rdcarray<TextureDescription> textures = renderer->GetTextures();
      rdcarray<ResourceDescription> resources = renderer->GetResources();

      bool found = false;
      for(uint32_t i = 0; i < textures.size(); i++)
      {
        // Compare ResourceId by extracting the numeric value via memcpy
        uint64_t texIdNum = ResourceIdToUint64(textures[i].resourceId);
        if(texIdNum == cfg.targetResourceIdValue)
        {
          targetTex = textures[i];
          targetId = textures[i].resourceId;
          found = true;
          break;
        }
      }

      if(!found)
      {
        std::cerr << "Error: target resource id " << cfg.targetResourceIdValue << " not found."
                  << std::endl;
        renderer->Shutdown();

        time_t finishedTime = time(NULL);
        WriteStatusFile(req.outputDir, req.partId, false, "resolve_target_texture",
                        "target resource id not found: " + std::to_string(cfg.targetResourceIdValue),
                        req.rowStart, req.rowEnd, 0, startedAt, FormatTimestamp(finishedTime),
                        (uint64_t)(finishedTime - startedTime) * 1000);
        return 1;
      }

      // Resolve resource name
      for(uint32_t i = 0; i < resources.size(); i++)
      {
        if(resources[i].resourceId == targetId)
        {
          targetResName = conv_str(resources[i].name);
          break;
        }
      }

      // Validate dimensions
      if(targetTex.width != cfg.targetWidth || targetTex.height != cfg.targetHeight)
      {
        std::cerr << "Error: target texture size " << targetTex.width << "x" << targetTex.height
                  << " does not match config " << cfg.targetWidth << "x" << cfg.targetHeight << "."
                  << std::endl;
        renderer->Shutdown();

        time_t finishedTime = time(NULL);
        WriteStatusFile(req.outputDir, req.partId, false, "validate_target",
                        "Texture size mismatch", req.rowStart, req.rowEnd, 0, startedAt,
                        FormatTimestamp(finishedTime),
                        (uint64_t)(finishedTime - startedTime) * 1000);
        return 1;
      }

      // Validate name contains
      if(!cfg.targetNameContains.empty() &&
         targetResName.find(cfg.targetNameContains) == std::string::npos)
      {
        std::cerr << "Error: target texture name '" << targetResName
                  << "' does not contain '" << cfg.targetNameContains << "'." << std::endl;
        renderer->Shutdown();

        time_t finishedTime = time(NULL);
        WriteStatusFile(req.outputDir, req.partId, false, "validate_target",
                        "Texture name does not contain '" + cfg.targetNameContains + "'",
                        req.rowStart, req.rowEnd, 0, startedAt, FormatTimestamp(finishedTime),
                        (uint64_t)(finishedTime - startedTime) * 1000);
        return 1;
      }

      // Validate format contains
      if(!cfg.formatContains.empty())
      {
        std::string fmtName = conv_str(targetTex.format.Name());
        if(fmtName.find(cfg.formatContains) == std::string::npos)
        {
          std::cerr << "Error: target texture format '" << fmtName
                    << "' does not contain '" << cfg.formatContains << "'." << std::endl;
          renderer->Shutdown();

          time_t finishedTime = time(NULL);
          WriteStatusFile(req.outputDir, req.partId, false, "validate_target",
                          "Texture format does not contain '" + cfg.formatContains + "'",
                          req.rowStart, req.rowEnd, 0, startedAt, FormatTimestamp(finishedTime),
                          (uint64_t)(finishedTime - startedTime) * 1000);
          return 1;
        }
      }
    }

    // ---- Step 5: Set frame event ----
    renderer->SetFrameEvent(cfg.eventId, true);

    // ---- Step 6: Sampling loop ----
    uint32_t sampleCount = (req.rowEnd - req.rowStart) * req.gridW;
    std::vector<SampleResult> results;
    results.reserve(sampleCount);

    std::string stageColumns;
    for(size_t s = 0; s < cfg.includeRanges.size(); s++)
    {
      if(s > 0)
        stageColumns += ",";
      stageColumns += cfg.includeRanges[s].name;
    }

    uint32_t lastProgressRow = req.rowStart;
    bool interrupted = false;

    for(uint32_t sy = req.rowStart; sy < req.rowEnd; sy++)
    {
      // Check kill signal
      if(killSignal)
      {
        std::cerr << "Interrupted by kill signal at row " << sy << "." << std::endl;
        interrupted = true;
        break;
      }

      // Progress every 8 global sample rows
      if(sy - req.rowStart > 0 && (sy % 8) == 0 && sy != lastProgressRow)
      {
        std::cout << "Sampling row " << sy << "/" << req.gridH << "..." << std::endl;
        lastProgressRow = sy;
      }

      for(uint32_t sx = 0; sx < req.gridW; sx++)
      {
        uint32_t px = PixelCenter(sx, targetTex.width, req.gridW);
        uint32_t py = PixelCenter(sy, targetTex.height, req.gridH);

        rdcarray<PixelModification> history =
          renderer->PixelHistory(targetId, px, py, Subresource(0, 0, 0), CompType::Typeless);

        SampleResult sr;
        sr.sampleX = sx;
        sr.sampleY = sy;
        sr.pixelX = px;
        sr.pixelY = py;
        ClassifyPixelHistory(history, cfg, sr);
        results.push_back(sr);
      }
    }

    if(interrupted)
    {
      renderer->Shutdown();

      time_t finishedTime = time(NULL);
      WriteStatusFile(req.outputDir, req.partId, false, "interrupted",
                      "Killed by signal at row " + std::to_string(req.rowStart), req.rowStart,
                      req.rowEnd, (uint32_t)results.size(), startedAt,
                      FormatTimestamp(finishedTime),
                      (uint64_t)(finishedTime - startedTime) * 1000);
      return 1;
    }

    // ---- Step 7: Compute part statistics ----
    uint32_t nonzeroCount = 0;
    double meanAccum = 0.0;
    uint32_t maxVal = 0;
    std::vector<uint32_t> visibleValues;
    visibleValues.reserve(results.size());

    // stage totals
    std::vector<uint32_t> stageTotals(cfg.includeRanges.size(), 0);
    uint32_t totalExcluded = 0;
    uint32_t totalUnclassified = 0;
    uint32_t totalIgnored = 0;

    for(size_t i = 0; i < results.size(); i++)
    {
      uint32_t vm = results[i].visibleModifications;
      visibleValues.push_back(vm);
      meanAccum += (double)vm;
      if(vm > maxVal)
        maxVal = vm;
      if(vm > 0)
        nonzeroCount++;

      for(size_t s = 0; s < cfg.includeRanges.size(); s++)
        stageTotals[s] += results[i].stageCounts[s];
      totalExcluded += results[i].excludedVisibleModifications;
      totalUnclassified += results[i].unclassifiedVisibleModifications;
      totalIgnored += results[i].ignoredVisibleModifications;
    }

    double mean = results.empty() ? 0.0 : meanAccum / (double)results.size();
    std::sort(visibleValues.begin(), visibleValues.end());

    uint32_t p50 = NearestRankPercentile(visibleValues, 50.0);
    uint32_t p75 = NearestRankPercentile(visibleValues, 75.0);
    uint32_t p90 = NearestRankPercentile(visibleValues, 90.0);
    uint32_t p95 = NearestRankPercentile(visibleValues, 95.0);
    uint32_t p99 = NearestRankPercentile(visibleValues, 99.0);

    // ---- Step 8: Atomic part output ----
    // Create temp dir
    std::string tmpDir = req.outputDir + "\\.overdraw_tmp_part-" + std::to_string(req.partId) +
                         "_" + std::to_string(GetCurrentProcessId());

    {
#ifdef _WIN32
      CreateDirectoryA(tmpDir.c_str(), NULL);
#endif
    }

    // Helper to write a file into tmpDir and treat failure as fatal.
    auto writeFatal = [&](const std::string &relName, const std::string &content) -> bool {
      std::string path = tmpDir + "\\" + relName;
      if(!WriteFileContent(path, content))
      {
        std::cerr << "Error: failed to write file '" << path << "'." << std::endl;
        return false;
      }
      return true;
    };

    // Write samples CSV
    {
      std::ostringstream csv;
      csv << "sample_x,sample_y,pixel_x,pixel_y,history_count_raw,visible_modifications,"
          << stageColumns << ",excluded_visible_modifications,unclassified_visible_modifications,"
             "ignored_visible_modifications\n";
      for(size_t i = 0; i < results.size(); i++)
      {
        const SampleResult &sr = results[i];
        csv << sr.sampleX << "," << sr.sampleY << "," << sr.pixelX << "," << sr.pixelY << ","
            << sr.historyCountRaw << "," << sr.visibleModifications;
        for(size_t s = 0; s < cfg.includeRanges.size(); s++)
          csv << "," << sr.stageCounts[s];
        csv << "," << sr.excludedVisibleModifications << "," << sr.unclassifiedVisibleModifications
            << "," << sr.ignoredVisibleModifications << "\n";
      }
      if(!writeFatal("samples.part-" + std::to_string(req.partId) + ".csv", csv.str()))
      {
        renderer->Shutdown();
        WriteStatusFile(req.outputDir, req.partId, false, "write_samples",
                        "Failed to write samples CSV", req.rowStart, req.rowEnd,
                        (uint32_t)results.size(), startedAt,
                        FormatTimestamp(time(NULL)),
                        (uint64_t)(time(NULL) - startedTime) * 1000);
        return 1;
      }
    }

    // Write sample events JSONL
    {
      std::ostringstream jsonl;
      for(size_t i = 0; i < results.size(); i++)
      {
        const SampleResult &sr = results[i];
        jsonl << "{\"sample_x\":" << sr.sampleX << ",\"sample_y\":" << sr.sampleY
              << ",\"pixel_x\":" << sr.pixelX << ",\"pixel_y\":" << sr.pixelY
              << ",\"visible_modifications\":" << sr.visibleModifications
              << ",\"history_count_raw\":" << sr.historyCountRaw << ",\"events\":[";
        for(size_t e = 0; e < sr.eventDetails.size(); e++)
        {
          if(e > 0)
            jsonl << ",";
          const SampleResult::EventDetail &det = sr.eventDetails[e];
          jsonl << "{\"event_id\":" << det.eventId;
          if(det.stageIndex >= 0)
            jsonl << ",\"stage\":\"" << JsonEscape(cfg.includeRanges[det.stageIndex].name) << "\"";
          jsonl << "}";
        }
        jsonl << "],\"excluded_visible_modifications\":" << sr.excludedVisibleModifications
              << ",\"unclassified_visible_modifications\":" << sr.unclassifiedVisibleModifications
              << ",\"ignored_visible_modifications\":" << sr.ignoredVisibleModifications << "}\n";
      }
      if(!writeFatal("sample_events.part-" + std::to_string(req.partId) + ".jsonl", jsonl.str()))
      {
        renderer->Shutdown();
        WriteStatusFile(req.outputDir, req.partId, false, "write_events",
                        "Failed to write sample_events JSONL", req.rowStart, req.rowEnd,
                        (uint32_t)results.size(), startedAt,
                        FormatTimestamp(time(NULL)),
                        (uint64_t)(time(NULL) - startedTime) * 1000);
        return 1;
      }
    }

    // Write summary JSON
    {
      std::ostringstream summ;
      summ << "{\n";
      summ << "  \"metric\": \"sampled_pixel_history_overdraw\",\n";
      summ << "  \"visible_rule\": \"PixelModification.Passed()\",\n";
      summ << "  \"part_id\": " << req.partId << ",\n";
      summ << "  \"row_start\": " << req.rowStart << ",\n";
      summ << "  \"row_end\": " << req.rowEnd << ",\n";
      summ << "  \"sample_grid\": [" << req.gridW << ", " << req.gridH << "],\n";
      summ << "  \"sample_count\": " << (uint32_t)results.size() << ",\n";
      summ << "  \"nonzero_sample_count\": " << nonzeroCount << ",\n";
      char covBuf[64];
      snprintf(covBuf, sizeof(covBuf), "%.6f",
               results.empty() ? 0.0 : (double)nonzeroCount / (double)results.size());
      summ << "  \"coverage_ratio\": " << covBuf << ",\n";
      char meanBuf[64];
      snprintf(meanBuf, sizeof(meanBuf), "%.17g", mean);
      summ << "  \"mean\": " << meanBuf << ",\n";
      summ << "  \"max\": " << maxVal << ",\n";
      summ << "  \"p50\": " << p50 << ",\n";
      summ << "  \"p75\": " << p75 << ",\n";
      summ << "  \"p90\": " << p90 << ",\n";
      summ << "  \"p95\": " << p95 << ",\n";
      summ << "  \"p99\": " << p99 << ",\n";
      // target
      {
        std::string fmtName = conv_str(targetTex.format.Name());
        summ << "  \"target\": {\n";
        summ << "    \"resource_id\": \"ResourceId::" << cfg.targetResourceIdValue << "\",\n";
        summ << "    \"resource_id_digits\": \"" << cfg.targetResourceIdValue << "\",\n";
        summ << "    \"name\": \"" << JsonEscape(targetResName) << "\",\n";
        summ << "    \"width\": " << targetTex.width << ",\n";
        summ << "    \"height\": " << targetTex.height << ",\n";
        summ << "    \"format\": \"" << JsonEscape(fmtName) << "\",\n";
        summ << "    \"ms_samp\": " << targetTex.msSamp << "\n";
        summ << "  },\n";
      }
      summ << "  \"requested_subresource\": {\"mip\": 0, \"slice\": 0, \"sample\": 0},\n";
      // include_ranges
      summ << "  \"include_ranges\": {";
      for(size_t s = 0; s < cfg.includeRanges.size(); s++)
      {
        if(s > 0)
          summ << ", ";
        summ << "\"" << JsonEscape(cfg.includeRanges[s].name) << "\": [" << cfg.includeRanges[s].start
             << ", " << cfg.includeRanges[s].end << "]";
      }
      summ << "},\n";
      // exclude_ranges
      summ << "  \"exclude_ranges\": {";
      for(size_t s = 0; s < cfg.excludeRanges.size(); s++)
      {
        if(s > 0)
          summ << ", ";
        summ << "\"" << JsonEscape(cfg.excludeRanges[s].name) << "\": [" << cfg.excludeRanges[s].start
             << ", " << cfg.excludeRanges[s].end << "]";
      }
      summ << "},\n";
      // stage_totals
      summ << "  \"stage_totals\": {";
      for(size_t s = 0; s < cfg.includeRanges.size(); s++)
      {
        if(s > 0)
          summ << ", ";
        summ << "\"" << JsonEscape(cfg.includeRanges[s].name) << "\": " << stageTotals[s];
      }
      summ << "},\n";
      // ignored_totals
      summ << "  \"ignored_totals\": {\n";
      summ << "    \"excluded_visible_modifications\": " << totalExcluded << ",\n";
      summ << "    \"unclassified_visible_modifications\": " << totalUnclassified << ",\n";
      summ << "    \"ignored_visible_modifications\": " << totalIgnored << "\n";
      summ << "  },\n";
      summ << "  \"capture_path\": \"" << JsonEscape(req.capturePath) << "\",\n";
      summ << "  \"config_path\": \"" << JsonEscape(req.configPath) << "\",\n";

      // config_sha256: SHA-256 of the raw config file bytes (traceability).
      std::string configSha256 = "unknown";
      {
        std::string configBytes;
        if(ReadFileBytes(req.configPath, configBytes))
          configSha256 = Sha256Hex(configBytes);
      }
      summ << "  \"config_sha256\": \"" << configSha256 << "\"\n";
      summ << "}\n";

      if(!writeFatal("summary.part-" + std::to_string(req.partId) + ".json", summ.str()))
      {
        renderer->Shutdown();
        WriteStatusFile(req.outputDir, req.partId, false, "write_summary",
                        "Failed to write summary JSON", req.rowStart, req.rowEnd,
                        (uint32_t)results.size(), startedAt,
                        FormatTimestamp(time(NULL)),
                        (uint64_t)(time(NULL) - startedTime) * 1000);
        return 1;
      }
    }

    // Write status to temp dir
    {
      time_t finishedTime = time(NULL);
      std::string finishedAt = FormatTimestamp(finishedTime);
      uint64_t elapsedMs = (uint64_t)(finishedTime - startedTime) * 1000;

      std::ostringstream st;
      st << "{\n";
      st << "  \"status\": \"success\",\n";
      st << "  \"part_id\": " << req.partId << ",\n";
      st << "  \"row_start\": " << req.rowStart << ",\n";
      st << "  \"row_end\": " << req.rowEnd << ",\n";
      st << "  \"sample_count\": " << (uint32_t)results.size() << ",\n";
      st << "  \"started_at\": \"" << JsonEscape(startedAt) << "\",\n";
      st << "  \"finished_at\": \"" << JsonEscape(finishedAt) << "\",\n";
      st << "  \"elapsed_ms\": " << elapsedMs << "\n";
      st << "}\n";
      if(!writeFatal("status.part-" + std::to_string(req.partId) + ".json", st.str()))
      {
        renderer->Shutdown();
        // Best-effort failure status to output dir (tmp status write failed)
        WriteStatusFile(req.outputDir, req.partId, false, "write_status",
                        "Failed to write status JSON", req.rowStart, req.rowEnd,
                        (uint32_t)results.size(), startedAt, finishedAt, elapsedMs);
        return 1;
      }
    }

    // ---- Atomic publish: move temp files to output dir ----
    {
      std::vector<std::string> partFiles = {
        "samples.part-" + std::to_string(req.partId) + ".csv",
        "sample_events.part-" + std::to_string(req.partId) + ".jsonl",
        "summary.part-" + std::to_string(req.partId) + ".json",
        "status.part-" + std::to_string(req.partId) + ".json",
      };
      bool publishOk = true;
      std::string publishError;
      for(size_t i = 0; i < partFiles.size(); i++)
      {
        std::string src = tmpDir + "\\" + partFiles[i];
        std::string dst = req.outputDir + "\\" + partFiles[i];
        // On Windows, MoveFileEx replaces existing target
        if(!MoveFileExA(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING))
        {
          // Fallback: copy and delete, but verify the copy succeeded.
          if(!CopyFileA(src.c_str(), dst.c_str(), FALSE))
          {
            publishOk = false;
            publishError = "Failed to publish " + partFiles[i] +
                           " (move and copy fallback both failed)";
            break;
          }
          DeleteFileA(src.c_str());
        }
      }
      // Remove temp directory (best effort)
      RemoveDirectoryA(tmpDir.c_str());

      if(!publishOk)
      {
        std::cerr << "Error: " << publishError << std::endl;
        renderer->Shutdown();
        WriteStatusFile(req.outputDir, req.partId, false, "publish",
                        publishError, req.rowStart, req.rowEnd,
                        (uint32_t)results.size(), startedAt,
                        FormatTimestamp(time(NULL)),
                        (uint64_t)(time(NULL) - startedTime) * 1000);
        return 1;
      }
    }

    renderer->Shutdown();

    std::cout << "Overdraw sampling complete. " << results.size() << " samples written to "
              << req.outputDir << std::endl;

    return 0;
    }
    catch(const std::exception &e)
    {
      std::cerr << "Error: unhandled exception during overdraw sampling: " << e.what()
                << std::endl;
      time_t finishedTime = time(NULL);
      WriteStatusFile(req.outputDir, req.partId, false, "unhandled_exception",
                      e.what(), req.rowStart, req.rowEnd, 0, startedAt,
                      FormatTimestamp(finishedTime),
                      (uint64_t)(finishedTime - startedTime) * 1000);
      return 1;
    }
    catch(...)
    {
      std::cerr << "Error: unknown unhandled exception during overdraw sampling." << std::endl;
      time_t finishedTime = time(NULL);
      WriteStatusFile(req.outputDir, req.partId, false, "unhandled_exception",
                      "unknown exception", req.rowStart, req.rowEnd, 0, startedAt,
                      FormatTimestamp(finishedTime),
                      (uint64_t)(finishedTime - startedTime) * 1000);
      return 1;
    }
  }

private:
  bool ResolveRequestFile(OverdrawRequest &req, OverdrawConfig &cfg)
  {
    JsonValue requestJson;
    std::string error;
    if(!ParseJsonFile(requestPath, requestJson, error))
    {
      std::cerr << "Error: " << error << std::endl;
      return false;
    }

    try
    {
      req.capturePath = ReadString(requestJson, "capture_path");
      req.configPath = ReadString(requestJson, "config_path");
      req.outputDir = ReadString(requestJson, "output_dir");

      // sample_grid optional, defaults from config
      const JsonValue *sg = requestJson.LookupPath("sample_grid");
      if(sg)
      {
        auto g = ReadUIntArray2(requestJson, "sample_grid");
        req.gridW = g[0];
        req.gridH = g[1];
      }

      // row_start / row_end optional
      const JsonValue *rs = requestJson.LookupPath("row_start");
      if(rs)
        req.rowStart = (uint32_t)ReadUInt(requestJson, "row_start");
      const JsonValue *re = requestJson.LookupPath("row_end");
      if(re)
        req.rowEnd = (uint32_t)ReadUInt(requestJson, "row_end");

      // part_id optional
      const JsonValue *pid = requestJson.LookupPath("part_id");
      if(pid)
        req.partId = (uint32_t)ReadUInt(requestJson, "part_id");
    }
    catch(const std::runtime_error &e)
    {
      std::cerr << "Error parsing request JSON: " << e.what() << std::endl;
      return false;
    }

    // Load config
    JsonValue configJson;
    if(!ParseJsonFile(req.configPath, configJson, error))
    {
      std::cerr << "Error loading config: " << error << std::endl;
      return false;
    }

    try
    {
      cfg = ParseConfig(configJson);
    }
    catch(const std::runtime_error &e)
    {
      std::cerr << "Error parsing config: " << e.what() << std::endl;
      return false;
    }

    // Apply defaults
    if(req.gridW == 0 || req.gridH == 0)
    {
      req.gridW = cfg.defaultGridW;
      req.gridH = cfg.defaultGridH;
    }
    if(req.rowEnd == 0)
    {
      req.rowStart = 0;
      req.rowEnd = req.gridH;
    }

    return true;
  }

  bool ResolveCLIFields(OverdrawRequest &req, OverdrawConfig &cfg)
  {
    req.capturePath = capturePath;
    req.configPath = configPath;
    req.outputDir = outputDir;

    // Parse grid
    if(!gridStr.empty())
    {
      if(!ParseGrid(gridStr, req.gridW, req.gridH))
        return false;
    }

    // Parse rows
    if(!rowsStr.empty())
    {
      if(!rowStartStr.empty() || !rowEndStr.empty())
      {
        std::cerr << "Error: --rows may not be mixed with --row-start/--row-end." << std::endl;
        return false;
      }
      if(!ParseRowRange(rowsStr, req.rowStart, req.rowEnd))
        return false;
    }
    else
    {
      if(!rowStartStr.empty())
        req.rowStart = (uint32_t)atoi(rowStartStr.c_str());
      if(!rowEndStr.empty())
        req.rowEnd = (uint32_t)atoi(rowEndStr.c_str());
    }

    // Parse part_id
    if(!partIdStr.empty())
      req.partId = (uint32_t)atoi(partIdStr.c_str());

    // Load config
    if(configPath.empty())
    {
      std::cerr << "Error: --config is required." << std::endl;
      return false;
    }
    JsonValue configJson;
    std::string error;
    if(!ParseJsonFile(configPath, configJson, error))
    {
      std::cerr << "Error loading config: " << error << std::endl;
      return false;
    }

    try
    {
      cfg = ParseConfig(configJson);
    }
    catch(const std::runtime_error &e)
    {
      std::cerr << "Error parsing config: " << e.what() << std::endl;
      return false;
    }

    // Apply defaults
    if(req.gridW == 0 || req.gridH == 0)
    {
      req.gridW = cfg.defaultGridW;
      req.gridH = cfg.defaultGridH;
    }
    if(req.rowEnd == 0)
    {
      req.rowStart = 0;
      req.rowEnd = req.gridH;
    }

    return true;
  }

  bool ParseGrid(const std::string &s, uint32_t &w, uint32_t &h)
  {
    // Accept WIDTHxHEIGHT or WIDTH,HEIGHT
    size_t sep = s.find('x');
    if(sep == std::string::npos)
      sep = s.find(',');
    if(sep == std::string::npos)
    {
      std::cerr << "Error: --grid format is WIDTHxHEIGHT or WIDTH,HEIGHT." << std::endl;
      return false;
    }
    std::string ws = s.substr(0, sep);
    std::string hs = s.substr(sep + 1);
    w = (uint32_t)atoi(ws.c_str());
    h = (uint32_t)atoi(hs.c_str());
    return true;
  }

  bool ParseRowRange(const std::string &s, uint32_t &start, uint32_t &end)
  {
    size_t comma = s.find(',');
    if(comma == std::string::npos)
    {
      std::cerr << "Error: --rows format is start,end." << std::endl;
      return false;
    }
    start = (uint32_t)atoi(s.substr(0, comma).c_str());
    end = (uint32_t)atoi(s.substr(comma + 1).c_str());
    return true;
  }
};

Command *CreateOverdrawSampleCommand()
{
  return new OverdrawSampleCommand();
}
