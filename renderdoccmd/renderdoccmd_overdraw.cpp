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
#include <array>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#else
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif

#include "stb/stb_image_write.h"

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

struct TransparentCounterRequest
{
  std::string capturePath;
  std::string configPath;
  std::string outputDir;
};

struct TransparentCounterTarget
{
  ResourceId id;
  std::string resourceId;
  std::string resourceIdDigits;
  std::string name;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t msSamp = 1;
  std::string format;
};

struct SkippedEvent
{
  uint32_t eventId = 0;
  std::string reason;
};

struct TransparentCounterEventPlan
{
  rdcarray<uint32_t> eventIds;
  uint32_t skippedNonDrawEvents = 0;
  uint32_t skippedDrawEvents = 0;
  std::vector<SkippedEvent> skippedEvents;
};

struct TransparentCounterImage
{
  uint32_t width = 0;
  uint32_t height = 0;
  std::vector<uint32_t> counters;
};

struct TransparentCounterStats
{
  double mean = 0.0;
  uint32_t p50 = 0;
  uint32_t p75 = 0;
  uint32_t p90 = 0;
  uint32_t p95 = 0;
  uint32_t p99 = 0;
  uint32_t max = 0;
};

static bool EnsureDirectoryExists(const std::string &dir)
{
  if(dir.empty())
    return false;

#ifdef _WIN32
  DWORD attrs = GetFileAttributesA(dir.c_str());
  if(attrs != INVALID_FILE_ATTRIBUTES)
    return (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;

  std::string partial;
  partial.reserve(dir.size());

  for(size_t i = 0; i < dir.size(); i++)
  {
    partial.push_back(dir[i]);

    bool atSeparator = dir[i] == '\\' || dir[i] == '/';
    bool atDriveRoot = (i == 2 && dir[1] == ':');

    if(!atSeparator && i + 1 != dir.size() && !atDriveRoot)
      continue;

    if(partial.size() == 2 && partial[1] == ':')
      continue;

    if(atSeparator && partial.size() == 3 && partial[1] == ':')
      continue;

    CreateDirectoryA(partial.c_str(), NULL);
  }

  return CreateDirectoryA(dir.c_str(), NULL) != 0 || GetLastError() == ERROR_ALREADY_EXISTS;
#else
  struct stat st = {};
  if(stat(dir.c_str(), &st) == 0)
    return S_ISDIR(st.st_mode);

  std::string partial;
  partial.reserve(dir.size());

  for(size_t i = 0; i < dir.size(); i++)
  {
    partial.push_back(dir[i]);

    if(dir[i] != '/' && i + 1 != dir.size())
      continue;

    if(partial == "/")
      continue;

    mkdir(partial.c_str(), 0777);
  }

  return mkdir(dir.c_str(), 0777) == 0 || errno == EEXIST;
#endif
}

static std::string TransparentCounterSha256(const std::vector<uint32_t> &counters)
{
  std::string bytes;
  bytes.reserve(counters.size() * sizeof(uint32_t));
  for(uint32_t value : counters)
  {
    bytes.push_back(char(value & 0xff));
    bytes.push_back(char((value >> 8) & 0xff));
    bytes.push_back(char((value >> 16) & 0xff));
    bytes.push_back(char((value >> 24) & 0xff));
  }
  return Sha256Hex(bytes);
}

static std::string FormatDoubleJson(double value)
{
  char buf[64] = {};
  snprintf(buf, sizeof(buf), "%.17g", value);
  return std::string(buf);
}

static void WriteTransparentCounterStatusFile(const std::string &outputDir, const char *status,
                                              const char *failedStep, const std::string &errorMsg,
                                              const std::string &startedAt,
                                              const std::string &finishedAt, uint64_t elapsedMs)
{
  std::ostringstream oss;
  oss << "{\n";
  oss << "  \"status\": \"" << status << "\"";

  if(strcmp(status, "success") == 0)
  {
    oss << ",\n";
    oss << "  \"metric\": \"transparent_overdraw_counter\",\n";
    oss << "  \"heatmap_path\": \"heatmap.png\",\n";
    oss << "  \"summary_path\": \"summary.json\",\n";
    oss << "  \"started_at\": \"" << JsonEscape(startedAt) << "\",\n";
    oss << "  \"finished_at\": \"" << JsonEscape(finishedAt) << "\",\n";
    oss << "  \"elapsed_ms\": " << elapsedMs << "\n";
  }
  else
  {
    oss << ",\n";
    oss << "  \"failed_step\": \"" << JsonEscape(failedStep ? failedStep : "") << "\",\n";
    oss << "  \"error\": \"" << JsonEscape(errorMsg) << "\",\n";
    oss << "  \"started_at\": \"" << JsonEscape(startedAt) << "\",\n";
    oss << "  \"finished_at\": \"" << JsonEscape(finishedAt) << "\",\n";
    oss << "  \"elapsed_ms\": " << elapsedMs << "\n";
  }

  oss << "}\n";
  WriteFileContent(outputDir + "\\status.json", oss.str());
}

static bool LoadOverdrawConfigForCounter(const std::string &configPath, OverdrawConfig &cfg,
                                         std::string &error)
{
  JsonValue configJson;
  if(!ParseJsonFile(configPath, configJson, error))
    return false;

  try
  {
    cfg = ParseConfig(configJson);
    return true;
  }
  catch(const std::runtime_error &e)
  {
    error = e.what();
    return false;
  }
}

static bool EventInIncludeRanges(const OverdrawConfig &cfg, uint32_t eventId)
{
  for(size_t i = 0; i < cfg.includeRanges.size(); i++)
  {
    if(eventId >= cfg.includeRanges[i].start && eventId <= cfg.includeRanges[i].end)
      return true;
  }

  return false;
}

static bool EventInExcludeRanges(const OverdrawConfig &cfg, uint32_t eventId)
{
  for(size_t i = 0; i < cfg.excludeRanges.size(); i++)
  {
    if(eventId >= cfg.excludeRanges[i].start && eventId <= cfg.excludeRanges[i].end)
      return true;
  }

  return false;
}

static const char *TransparentCounterColorBucket(uint32_t count)
{
  if(count >= 12)
    return "12_plus";
  if(count >= 10)
    return "10_11";
  if(count >= 8)
    return "8_9";
  if(count >= 5)
    return "5_7";
  if(count == 4)
    return "4";
  if(count == 3)
    return "3";
  if(count == 2)
    return "2";
  if(count == 1)
    return "1";
  return "0";
}

static std::array<uint8_t, 4> TransparentCounterColor(uint32_t count)
{
  if(count >= 12)
    return {{255, 255, 255, 255}};
  if(count >= 10)
    return {{255, 96, 192, 255}};
  if(count >= 8)
    return {{255, 0, 255, 255}};
  if(count >= 5)
    return {{255, 0, 0, 255}};
  if(count == 4)
    return {{255, 220, 0, 255}};
  if(count == 3)
    return {{0, 220, 80, 255}};
  if(count == 2)
    return {{0, 220, 255, 255}};
  if(count == 1)
    return {{0, 64, 255, 255}};
  return {{0, 0, 0, 255}};
}

static TransparentCounterStats ComputeTransparentCounterStats(const std::vector<uint32_t> &values)
{
  TransparentCounterStats stats;
  if(values.empty())
    return stats;

  uint64_t sum = 0;
  std::vector<uint32_t> sorted = values;
  std::sort(sorted.begin(), sorted.end());

  for(size_t i = 0; i < values.size(); i++)
    sum += values[i];

  stats.mean = double(sum) / double(values.size());
  stats.p50 = NearestRankPercentile(sorted, 50.0);
  stats.p75 = NearestRankPercentile(sorted, 75.0);
  stats.p90 = NearestRankPercentile(sorted, 90.0);
  stats.p95 = NearestRankPercentile(sorted, 95.0);
  stats.p99 = NearestRankPercentile(sorted, 99.0);
  stats.max = sorted.back();
  return stats;
}

static bool WriteTransparentCounterHeatmap(const std::string &outputDir,
                                           const TransparentCounterImage &image,
                                           std::string &error)
{
  if(image.width == 0 || image.height == 0)
  {
    error = "Counter image has invalid dimensions";
    return false;
  }

  if(image.counters.size() != size_t(image.width) * size_t(image.height))
  {
    error = "Counter image size does not match dimensions";
    return false;
  }

  std::vector<uint8_t> rgba;
  rgba.resize(image.counters.size() * 4);

  for(size_t i = 0; i < image.counters.size(); i++)
  {
    std::array<uint8_t, 4> color = TransparentCounterColor(image.counters[i]);
    rgba[i * 4 + 0] = color[0];
    rgba[i * 4 + 1] = color[1];
    rgba[i * 4 + 2] = color[2];
    rgba[i * 4 + 3] = color[3];
  }

  std::string heatmapPath = outputDir + "\\heatmap.png";
  int ret = stbi_write_png(heatmapPath.c_str(), (int)image.width, (int)image.height, 4,
                           rgba.data(), (int)image.width * 4);
  if(ret == 0)
  {
    error = "Failed to write heatmap PNG";
    return false;
  }

  return true;
}

static bool WriteTransparentCounterSummary(const std::string &outputDir,
                                           const TransparentCounterTarget &target,
                                           const OverdrawConfig &cfg,
                                           const TransparentCounterEventPlan &plan,
                                           const TransparentCounterImage &image,
                                           const TransparentOverdrawCounterDetails &details,
                                           const std::string &capturePath,
                                           const std::string &configPath)
{
  const uint64_t pixelCount = uint64_t(image.width) * uint64_t(image.height);
  uint64_t nonzeroPixels = 0;

  uint64_t bucket0 = 0;
  uint64_t bucket1 = 0;
  uint64_t bucket2 = 0;
  uint64_t bucket3 = 0;
  uint64_t bucket4 = 0;
  uint64_t bucket5to7 = 0;
  uint64_t bucket8to9 = 0;
  uint64_t bucket10to11 = 0;
  uint64_t bucket12Plus = 0;

  std::vector<uint32_t> allValues;
  std::vector<uint32_t> nonzeroValues;
  allValues.reserve(image.counters.size());
  nonzeroValues.reserve(image.counters.size());

  for(size_t i = 0; i < image.counters.size(); i++)
  {
    const uint32_t count = image.counters[i];
    allValues.push_back(count);

    switch(count)
    {
      case 0: bucket0++; break;
      case 1: bucket1++; break;
      case 2: bucket2++; break;
      case 3: bucket3++; break;
      case 4: bucket4++; break;
      default:
      {
        if(count >= 12)
          bucket12Plus++;
        else if(count >= 10)
          bucket10to11++;
        else if(count >= 8)
          bucket8to9++;
        else
          bucket5to7++;
        break;
      }
    }

    if(count > 0)
    {
      nonzeroPixels++;
      nonzeroValues.push_back(count);
    }
  }

  TransparentCounterStats allStats = ComputeTransparentCounterStats(allValues);
  TransparentCounterStats nonzeroStats = ComputeTransparentCounterStats(nonzeroValues);

  std::string configSha256 = "unknown";
  std::string configBytes;
  if(ReadFileBytes(configPath, configBytes))
    configSha256 = Sha256Hex(configBytes);

  const bool honorDepth = details.honorDepthRequested;
  const char *depthTestMode = "disabled";
  if(honorDepth)
  {
    if(details.honoredEvents == 0 && details.fallbackEvents == 0)
      depthTestMode = "empty";
    else if(details.honoredEvents > 0 && details.fallbackEvents == 0)
      depthTestMode = "honored";
    else if(details.honoredEvents == 0 && details.fallbackEvents > 0)
      depthTestMode = "fallback";
    else
      depthTestMode = "mixed";
  }

  const char *metricNote = honorDepth
                               ? "Same heatmap color scale as sampled_pixel_history_overdraw, but "
                                 "this is a full-resolution D3D11 transparent coverage counter "
                                 "for hotspot localization only; strict direct-copy depth forms "
                                 "honor the original depth test and other events fall back per "
                                 "event, so it is not PixelHistory-equivalent."
                               : "Same heatmap color scale as sampled_pixel_history_overdraw, but "
                                 "this is a full-resolution D3D11 transparent coverage counter "
                                 "for hotspot localization only; it intentionally ignores "
                                 "original depth/stencil tests and is not PixelHistory-equivalent.";
  const char *counterRule = honorDepth
                                ? "Count one included transparent draw fragment when the replayed "
                                  "draw reaches the synthetic counting DSV after original "
                                  "shader/scissor/sample-mask behavior and, when supported for the "
                                  "event, the original depth test, and would write the selected "
                                  "color target. Stencil test is overridden to always-pass with "
                                  "INCR_SAT for counting. Depth write is always disabled. "
                                  "Unsupported depth-resource cases fall back to the legacy "
                                  "depth-disabled counting path."
                                : "Count one included transparent draw fragment when the replayed "
                                  "draw reaches the synthetic counting DSV after original "
                                  "shader/scissor/sample-mask behavior and would write the "
                                  "selected color target. Original depth/stencil tests are "
                                  "intentionally ignored; do not weight by alpha or blend result.";

  std::ostringstream oss;
  oss << "{\n";
  oss << "  \"metric\": \"transparent_overdraw_counter\",\n";
  oss << "  \"metric_note\": \"" << JsonEscape(metricNote) << "\",\n";
  oss << "  \"color_scale\": \"same_as_sampled_pixel_history_overdraw\",\n";
  oss << "  \"counter_rule\": \"" << JsonEscape(counterRule) << "\",\n";
  oss << "  \"honor_depth_test\": " << (honorDepth ? "true" : "false") << ",\n";
  oss << "  \"honor_depth_test_requested\": " << (honorDepth ? "true" : "false") << ",\n";
  oss << "  \"depth_test_mode\": \"" << depthTestMode << "\",\n";
  oss << "  \"depth_test_honored_events\": " << details.honoredEvents << ",\n";
  oss << "  \"depth_test_fallback_events\": " << details.fallbackEvents << ",\n";
  oss << "  \"depth_test_fallback_reasons\": {";
  for(size_t i = 0; i < details.fallbackReasons.size(); i++)
  {
    if(i > 0)
      oss << ", ";
    oss << "\"" << JsonEscape(conv_str(details.fallbackReasons[i].first)) << "\": "
        << details.fallbackReasons[i].second;
  }
  oss << "},\n";
  oss << "  \"counter_sha256\": \"" << TransparentCounterSha256(image.counters) << "\",\n";
  oss << "  \"target\": {\n";
  oss << "    \"resource_id\": \"" << JsonEscape(target.resourceId) << "\",\n";
  oss << "    \"resource_id_digits\": \"" << JsonEscape(target.resourceIdDigits) << "\",\n";
  oss << "    \"name\": \"" << JsonEscape(target.name) << "\",\n";
  oss << "    \"width\": " << target.width << ",\n";
  oss << "    \"height\": " << target.height << ",\n";
  oss << "    \"format\": \"" << JsonEscape(target.format) << "\",\n";
  oss << "    \"ms_samp\": " << target.msSamp << "\n";
  oss << "  },\n";
  oss << "  \"include_ranges\": {";
  for(size_t i = 0; i < cfg.includeRanges.size(); i++)
  {
    if(i > 0)
      oss << ", ";
    oss << "\"" << JsonEscape(cfg.includeRanges[i].name) << "\": [" << cfg.includeRanges[i].start
        << ", " << cfg.includeRanges[i].end << "]";
  }
  oss << "},\n";
  oss << "  \"exclude_ranges\": {";
  for(size_t i = 0; i < cfg.excludeRanges.size(); i++)
  {
    if(i > 0)
      oss << ", ";
    oss << "\"" << JsonEscape(cfg.excludeRanges[i].name) << "\": [" << cfg.excludeRanges[i].start
        << ", " << cfg.excludeRanges[i].end << "]";
  }
  oss << "},\n";
  oss << "  \"event_filter\": {\n";
  oss << "    \"range_source\": \"include_ranges_minus_exclude_ranges\",\n";
  oss << "    \"counted_draw_events\": " << plan.eventIds.size() << ",\n";
  oss << "    \"skipped_non_draw_events\": " << plan.skippedNonDrawEvents << ",\n";
  oss << "    \"skipped_draw_events\": " << plan.skippedDrawEvents << ",\n";
  oss << "    \"skipped_events\": [";
  for(size_t i = 0; i < plan.skippedEvents.size(); i++)
  {
    if(i > 0)
      oss << ", ";
    oss << "{\"event_id\": " << plan.skippedEvents[i].eventId << ", \"reason\": \""
        << JsonEscape(plan.skippedEvents[i].reason) << "\"}";
  }
  oss << "]\n";
  oss << "  },\n";
  oss << "  \"pixel_count\": " << pixelCount << ",\n";
  oss << "  \"nonzero_pixels\": " << nonzeroPixels << ",\n";
  oss << "  \"coverage_ratio\": "
      << FormatDoubleJson(pixelCount == 0 ? 0.0 : double(nonzeroPixels) / double(pixelCount))
      << ",\n";
  oss << "  \"all_pixels\": {\n";
  oss << "    \"mean\": " << FormatDoubleJson(allStats.mean) << ",\n";
  oss << "    \"p50\": " << allStats.p50 << ",\n";
  oss << "    \"p75\": " << allStats.p75 << ",\n";
  oss << "    \"p90\": " << allStats.p90 << ",\n";
  oss << "    \"p95\": " << allStats.p95 << ",\n";
  oss << "    \"p99\": " << allStats.p99 << ",\n";
  oss << "    \"max\": " << allStats.max << "\n";
  oss << "  },\n";
  oss << "  \"nonzero_pixels_stats\": {\n";
  oss << "    \"mean\": " << FormatDoubleJson(nonzeroStats.mean) << ",\n";
  oss << "    \"p50\": " << nonzeroStats.p50 << ",\n";
  oss << "    \"p75\": " << nonzeroStats.p75 << ",\n";
  oss << "    \"p90\": " << nonzeroStats.p90 << ",\n";
  oss << "    \"p95\": " << nonzeroStats.p95 << ",\n";
  oss << "    \"p99\": " << nonzeroStats.p99 << ",\n";
  oss << "    \"max\": " << nonzeroStats.max << "\n";
  oss << "  },\n";
  oss << "  \"color_bucket_pixels\": {\n";
  oss << "    \"0\": " << bucket0 << ",\n";
  oss << "    \"1\": " << bucket1 << ",\n";
  oss << "    \"2\": " << bucket2 << ",\n";
  oss << "    \"3\": " << bucket3 << ",\n";
  oss << "    \"4\": " << bucket4 << ",\n";
  oss << "    \"5_7\": " << bucket5to7 << ",\n";
  oss << "    \"8_9\": " << bucket8to9 << ",\n";
  oss << "    \"10_11\": " << bucket10to11 << ",\n";
  oss << "    \"12_plus\": " << bucket12Plus << "\n";
  oss << "  },\n";
  oss << "  \"heatmap_path\": \"heatmap.png\",\n";
  oss << "  \"capture_path\": \"" << JsonEscape(capturePath) << "\",\n";
  oss << "  \"config_path\": \"" << JsonEscape(configPath) << "\",\n";
  oss << "  \"config_sha256\": \"" << JsonEscape(configSha256) << "\"\n";
  oss << "}\n";

  return WriteFileContent(outputDir + "\\summary.json", oss.str());
}

static bool BuildTransparentCounterEventPlan(IReplayController *renderer, const OverdrawConfig &cfg,
                                             const TransparentCounterTarget &target,
                                             TransparentCounterEventPlan &plan,
                                             std::string &error)
{
  std::vector<const ActionDescription *> actions;
  actions.reserve(4096);

  std::vector<const rdcarray<ActionDescription> *> stack;
  stack.push_back(&renderer->GetRootActions());

  while(!stack.empty())
  {
    const rdcarray<ActionDescription> *current = stack.back();
    stack.pop_back();

    for(size_t i = 0; i < current->size(); i++)
    {
      const ActionDescription &action = (*current)[i];
      if(action.eventId != 0 && !action.IsFakeMarker())
        actions.push_back(&action);
      if(!action.children.empty())
        stack.push_back(&action.children);
    }
  }

  std::sort(actions.begin(), actions.end(),
            [](const ActionDescription *a, const ActionDescription *b) { return a->eventId < b->eventId; });

  for(size_t i = 0; i < actions.size(); i++)
  {
    const ActionDescription &action = *actions[i];

    if(!EventInIncludeRanges(cfg, action.eventId) || EventInExcludeRanges(cfg, action.eventId))
      continue;

    if(!(action.flags & ActionFlags::Drawcall))
    {
      plan.skippedNonDrawEvents++;

      SkippedEvent skipped;
      skipped.eventId = action.eventId;

      if(action.flags & (ActionFlags::Copy | ActionFlags::Resolve))
        skipped.reason = "copy_or_blit";
      else if(action.flags & ActionFlags::Clear)
        skipped.reason = "clear";
      else if(action.flags & (ActionFlags::Dispatch | ActionFlags::MeshDispatch | ActionFlags::DispatchRay))
        skipped.reason = "dispatch";
      else
        skipped.reason = "non_draw";

      plan.skippedEvents.push_back(skipped);
      continue;
    }

    renderer->SetFrameEvent(action.eventId, true);
    const D3D11Pipe::State *pipe = renderer->GetD3D11PipelineState();
    if(pipe == NULL)
    {
      error = "D3D11 pipeline state is unavailable while building the transparent overdraw event plan";
      return false;
    }

    const D3D11Pipe::OutputMerger &om = pipe->outputMerger;
    int rtIndex = -1;
    for(size_t rt = 0; rt < om.renderTargets.size(); rt++)
    {
      if(om.renderTargets[rt].resource == target.id)
      {
        rtIndex = (int)rt;
        break;
      }
    }

    if(rtIndex < 0)
    {
      plan.skippedDrawEvents++;
      plan.skippedEvents.push_back({action.eventId, "target_mismatch"});
      continue;
    }

    size_t blendIndex = om.blendState.independentBlend ? (size_t)rtIndex : 0;
    if(blendIndex >= om.blendState.blends.size())
      blendIndex = om.blendState.blends.empty() ? SIZE_MAX : 0;

    if(blendIndex == SIZE_MAX || om.blendState.blends[blendIndex].writeMask == 0)
    {
      plan.skippedDrawEvents++;
      plan.skippedEvents.push_back({action.eventId, "target_color_write_disabled"});
      continue;
    }

    plan.eventIds.push_back(action.eventId);
  }

  return true;
}

struct TransparentOverdrawCounterCommand : public Command
{
private:
  std::string capturePath;
  std::string configPath;
  std::string outputDir;
  bool honorDepth = false;

public:
  virtual void AddOptions(cmdline::parser &parser)
  {
    parser.add<std::string>("capture", 0, "Path to the .rdc capture file", true);
    parser.add<std::string>("config", 0,
                            "Path to an overdraw-discover-dual generated config JSON", true);
    parser.add<std::string>("output-dir", 0,
                            "Directory for heatmap.png, summary.json, and status.json", true);
    parser.add("honor-depth", 0,
               "Honor original depth testing when supported; fall back per event otherwise");
    parser.stop_at_rest(true);
  }

  virtual const char *Description()
  {
    return "Render a full-resolution transparent overdraw heatmap for one discovered target.";
  }
  virtual bool IsInternalOnly() { return false; }
  virtual bool IsCaptureCommand() { return false; }
  virtual bool HandlesUsageManually() { return false; }

  virtual bool Parse(cmdline::parser &parser, GlobalEnvironment &)
  {
    capturePath = parser.get<std::string>("capture");
    configPath = parser.get<std::string>("config");
    outputDir = parser.get<std::string>("output-dir");
    honorDepth = parser.exist("honor-depth");
    return true;
  }

  virtual int Execute(const CaptureOptions &)
  {
    time_t startedTime = time(NULL);
    std::string startedAt = FormatTimestamp(startedTime);

    TransparentCounterRequest req;
    req.capturePath = capturePath;
    req.configPath = configPath;
    req.outputDir = outputDir;

    if(!EnsureDirectoryExists(req.outputDir))
    {
      std::cerr << "Error: failed to create output directory '" << req.outputDir << "'." << std::endl;
      return 1;
    }

    OverdrawConfig cfg;
    std::string error;
    if(!LoadOverdrawConfigForCounter(req.configPath, cfg, error))
    {
      std::cerr << "Error loading config: " << error << std::endl;
      time_t finishedTime = time(NULL);
      WriteTransparentCounterStatusFile(req.outputDir, "failed", "load_config", error, startedAt,
                                        FormatTimestamp(finishedTime),
                                        uint64_t(finishedTime - startedTime) * 1000);
      return 1;
    }

    ICaptureFile *file = RENDERDOC_OpenCaptureFile();
    ResultDetails res = file->OpenFile(conv_str(req.capturePath), "rdc", NULL);
    if(res.code != ResultCode::Succeeded)
    {
      std::string msg = "Cannot open capture file: " + req.capturePath + " (" + conv_str(res.Message()) + ")";
      std::cerr << "Error: " << msg << std::endl;
      file->Shutdown();

      time_t finishedTime = time(NULL);
      WriteTransparentCounterStatusFile(req.outputDir, "failed", "open_capture", msg, startedAt,
                                        FormatTimestamp(finishedTime),
                                        uint64_t(finishedTime - startedTime) * 1000);
      return 1;
    }

    IReplayController *renderer = NULL;
    ResultDetails openRes = {};
    rdctie(openRes, renderer) = file->OpenCapture(ReplayOptions(), NULL);
    file->Shutdown();

    if(!openRes.OK())
    {
      std::string msg = conv_str(openRes.Message());
      std::cerr << "Error: " << msg << std::endl;

      time_t finishedTime = time(NULL);
      WriteTransparentCounterStatusFile(req.outputDir, "failed", "open_capture_replay", msg,
                                        startedAt, FormatTimestamp(finishedTime),
                                        uint64_t(finishedTime - startedTime) * 1000);
      return 1;
    }

    APIProperties apiProps = renderer->GetAPIProperties();
    if(apiProps.pipelineType != GraphicsAPI::D3D11)
    {
      std::string msg = "transparent-overdraw-counter MVP supports D3D11 captures only";
      renderer->Shutdown();

      time_t finishedTime = time(NULL);
      WriteTransparentCounterStatusFile(req.outputDir, "unsupported", "validate_capture", msg,
                                        startedAt, FormatTimestamp(finishedTime),
                                        uint64_t(finishedTime - startedTime) * 1000);
      return 1;
    }

    TransparentCounterTarget target;
    {
      const rdcarray<TextureDescription> &textures = renderer->GetTextures();
      const rdcarray<ResourceDescription> &resources = renderer->GetResources();

      bool found = false;
      for(size_t i = 0; i < textures.size(); i++)
      {
        if(ResourceIdToUint64(textures[i].resourceId) != cfg.targetResourceIdValue)
          continue;

        target.id = textures[i].resourceId;
        target.resourceId = ResourceIdToString(textures[i].resourceId);
        target.resourceIdDigits = ResourceIdDigitsString(textures[i].resourceId);
        target.width = textures[i].width;
        target.height = textures[i].height;
        target.msSamp = textures[i].msSamp;
        target.format = conv_str(textures[i].format.Name());
        found = true;
        break;
      }

      if(found)
      {
        for(size_t i = 0; i < resources.size(); i++)
        {
          if(resources[i].resourceId == target.id)
          {
            target.name = conv_str(resources[i].name);
            break;
          }
        }
      }

      if(!found)
      {
        renderer->Shutdown();
        time_t finishedTime = time(NULL);
        WriteTransparentCounterStatusFile(
            req.outputDir, "failed", "resolve_target_texture",
            "Target resource id not found: " + std::to_string(cfg.targetResourceIdValue), startedAt,
            FormatTimestamp(finishedTime), uint64_t(finishedTime - startedTime) * 1000);
        return 1;
      }

      if(target.width != cfg.targetWidth || target.height != cfg.targetHeight)
      {
        renderer->Shutdown();
        time_t finishedTime = time(NULL);
        WriteTransparentCounterStatusFile(req.outputDir, "failed", "validate_target",
                                          "Target size does not match config", startedAt,
                                          FormatTimestamp(finishedTime),
                                          uint64_t(finishedTime - startedTime) * 1000);
        return 1;
      }

      if(target.msSamp != 1)
      {
        renderer->Shutdown();
        time_t finishedTime = time(NULL);
        WriteTransparentCounterStatusFile(
            req.outputDir, "unsupported", "validate_target",
            "transparent-overdraw-counter MVP does not support MSAA targets", startedAt,
            FormatTimestamp(finishedTime), uint64_t(finishedTime - startedTime) * 1000);
        return 1;
      }

      if(!cfg.targetNameContains.empty() &&
         target.name.find(cfg.targetNameContains) == std::string::npos)
      {
        renderer->Shutdown();
        time_t finishedTime = time(NULL);
        WriteTransparentCounterStatusFile(
            req.outputDir, "failed", "validate_target",
            "Texture name does not contain '" + cfg.targetNameContains + "'", startedAt,
            FormatTimestamp(finishedTime), uint64_t(finishedTime - startedTime) * 1000);
        return 1;
      }

      if(!cfg.formatContains.empty() &&
         target.format.find(cfg.formatContains) == std::string::npos)
      {
        renderer->Shutdown();
        time_t finishedTime = time(NULL);
        WriteTransparentCounterStatusFile(
            req.outputDir, "failed", "validate_target",
            "Texture format does not contain '" + cfg.formatContains + "'", startedAt,
            FormatTimestamp(finishedTime), uint64_t(finishedTime - startedTime) * 1000);
        return 1;
      }
    }

    TransparentCounterEventPlan plan;
    if(!BuildTransparentCounterEventPlan(renderer, cfg, target, plan, error))
    {
      renderer->Shutdown();
      time_t finishedTime = time(NULL);
      WriteTransparentCounterStatusFile(req.outputDir, "failed", "build_event_plan", error,
                                        startedAt, FormatTimestamp(finishedTime),
                                        uint64_t(finishedTime - startedTime) * 1000);
      return 1;
    }

    ResultDetails counterRes = {};
    rdcarray<uint32_t> counterValues;
    TransparentOverdrawCounterDetails counterDetails = {};
    rdctie(counterRes, counterValues) =
        renderer->RenderTransparentOverdrawCounter(target.id, plan.eventIds, honorDepth,
                                                   counterDetails);

    if(!counterRes.OK())
    {
      const char *status = (counterRes.code == ResultCode::APIUnsupported ||
                            counterRes.code == ResultCode::APIHardwareUnsupported)
                               ? "unsupported"
                               : "failed";
      renderer->Shutdown();
      time_t finishedTime = time(NULL);
      WriteTransparentCounterStatusFile(req.outputDir, status, "render_counter",
                                        conv_str(counterRes.Message()), startedAt,
                                        FormatTimestamp(finishedTime),
                                        uint64_t(finishedTime - startedTime) * 1000);
      return 1;
    }

    TransparentCounterImage image;
    image.width = target.width;
    image.height = target.height;
    image.counters.assign(counterValues.begin(), counterValues.end());

    if(image.counters.size() != size_t(image.width) * size_t(image.height))
    {
      renderer->Shutdown();
      time_t finishedTime = time(NULL);
      WriteTransparentCounterStatusFile(req.outputDir, "failed", "validate_counter_image",
                                        "Counter image size does not match target dimensions",
                                        startedAt, FormatTimestamp(finishedTime),
                                        uint64_t(finishedTime - startedTime) * 1000);
      return 1;
    }

    if(!WriteTransparentCounterHeatmap(req.outputDir, image, error))
    {
      renderer->Shutdown();
      time_t finishedTime = time(NULL);
      WriteTransparentCounterStatusFile(req.outputDir, "failed", "write_heatmap", error,
                                        startedAt, FormatTimestamp(finishedTime),
                                        uint64_t(finishedTime - startedTime) * 1000);
      return 1;
    }

    if(!WriteTransparentCounterSummary(req.outputDir, target, cfg, plan, image, counterDetails,
                                       req.capturePath, req.configPath))
    {
      renderer->Shutdown();
      time_t finishedTime = time(NULL);
      WriteTransparentCounterStatusFile(req.outputDir, "failed", "write_summary",
                                        "Failed to write summary.json", startedAt,
                                        FormatTimestamp(finishedTime),
                                        uint64_t(finishedTime - startedTime) * 1000);
      return 1;
    }

    renderer->Shutdown();

    time_t finishedTime = time(NULL);
    WriteTransparentCounterStatusFile(req.outputDir, "success", NULL, "", startedAt,
                                      FormatTimestamp(finishedTime),
                                      uint64_t(finishedTime - startedTime) * 1000);

    std::cout << "Transparent overdraw counter complete. Output written to " << req.outputDir
              << std::endl;
    return 0;
  }
};

Command *CreateTransparentOverdrawCounterCommand()
{
  return new TransparentOverdrawCounterCommand();
}

// ---------------------------------------------------------------------------
// OverdrawDiscoverCommand
//
// Opens a capture headlessly, inspects textures/usages/actions, ranks color
// render target candidates, and writes discover_report.json plus an
// auto-generated overdraw.autodiscovered.config.json suitable for the
// overdraw-sample command.
// ---------------------------------------------------------------------------

// Target class is used to filter out render targets that are plausible color
// writes but are the wrong *kind* of color target for overdraw analysis:
// swapchain presents, GUI/view composites, depth/stencil, shadowmaps, and
// small post-process intermediates. By default only camera-color candidates
// are accepted; pass --target-class any to disable filtering.
enum class TargetClass
{
  Unknown,
  CameraColor,        // e.g. _CameraColorAttachmentA_*
  Swapchain,          // e.g. "Swapchain Image *"
  GuiViewComposite,   // e.g. GUIViewHDRRT, GameView RT, *ViewRT
  DepthStencil,       // depth/stencil formats or names
  Shadowmap,          // *Shadowmap*
  PostProcessIntermediate,    // *Bloom*, *Mip*, small intermediates
};

static const char *TargetClassName(TargetClass tc)
{
  switch(tc)
  {
    case TargetClass::CameraColor: return "camera_color";
    case TargetClass::Swapchain: return "swapchain";
    case TargetClass::GuiViewComposite: return "gui_view_composite";
    case TargetClass::DepthStencil: return "depth_stencil";
    case TargetClass::Shadowmap: return "shadowmap";
    case TargetClass::PostProcessIntermediate: return "post_process_intermediate";
    case TargetClass::Unknown:
    default: return "unknown";
  }
}

// Parse a --target-class argument value into a TargetClass. Returns
// TargetClass::Unknown for "any" (meaning: do not filter).
static TargetClass ParseTargetClass(const std::string &s)
{
  if(s == "any" || s == "all")
    return TargetClass::Unknown;
  if(s == "camera_color" || s == "camera-color")
    return TargetClass::CameraColor;
  if(s == "swapchain")
    return TargetClass::Swapchain;
  if(s == "gui_view_composite" || s == "gui-view-composite")
    return TargetClass::GuiViewComposite;
  if(s == "depth_stencil" || s == "depth-stencil")
    return TargetClass::DepthStencil;
  if(s == "shadowmap")
    return TargetClass::Shadowmap;
  if(s == "post_process_intermediate" || s == "post-process-intermediate")
    return TargetClass::PostProcessIntermediate;
  // Unrecognized -> default (camera_color) treated as unknown selector
  return TargetClass::Unknown;
}

struct DiscoverCandidate
{
  ResourceId resourceId;
  uint64_t resourceIdValue = 0;
  std::string name;
  uint32_t width = 0;
  uint32_t height = 0;
  std::string format;
  uint32_t msSamp = 1;
  uint32_t firstColorEvent = 0;
  uint32_t lastColorEvent = 0;
  uint32_t colorUsageCount = 0;
  uint32_t outputSlotUsageCount = 0;
  TargetClass targetClass = TargetClass::Unknown;
  int score = 0;
  std::vector<std::string> scoreReasons;
};

static TargetClass ClassifyTarget(const DiscoverCandidate &c)
{
  const std::string &n = c.name;
  const std::string &f = c.format;

  // Depth/stencil by format
  if(f.find("D32") != std::string::npos || f.find("D24") != std::string::npos ||
     f.find("D16") != std::string::npos || f.find("DEPTH") != std::string::npos ||
     f.find("Depth") != std::string::npos || f.find("S8") != std::string::npos)
    return TargetClass::DepthStencil;

  // Depth by name
  if(n.find("Depth") != std::string::npos || n.find("depth") != std::string::npos)
    return TargetClass::DepthStencil;

  // Shadowmap by name
  if(n.find("Shadowmap") != std::string::npos || n.find("shadowmap") != std::string::npos)
    return TargetClass::Shadowmap;

  // Swapchain presents
  if(n.find("Swapchain") != std::string::npos || n.find("swapchain") != std::string::npos ||
     n.find("BackBuffer") != std::string::npos || n.find("Backbuffer") != std::string::npos)
    return TargetClass::Swapchain;

  // GUI / view composites. These are final-composite HDR/LDR RTs that a
  // camera overdraw analysis should NOT pick by default.
  if(n.find("GUIView") != std::string::npos || n.find("GameView") != std::string::npos ||
     n.find("UIView") != std::string::npos || n.find("OverlayRT") != std::string::npos ||
     n.find("CompositeRT") != std::string::npos)
    return TargetClass::GuiViewComposite;

  // Camera color attachments (URP/HDRP naming convention)
  if(n.find("CameraColorAttachment") != std::string::npos ||
     n.find("CameraColor") != std::string::npos)
    return TargetClass::CameraColor;

  // Post-process intermediates (bloom mips, blit temporaries, etc.)
  if(n.find("Bloom") != std::string::npos || n.find("Mip") != std::string::npos ||
     n.find("PostProcess") != std::string::npos || n.find("TemporalRT") != std::string::npos)
    return TargetClass::PostProcessIntermediate;

  // Small intermediates (< 720p in either dim) that we cannot classify fall
  // into the post-process intermediate bucket so they are filtered out by
  // default.
  if((uint64_t)c.width < 1280ull || (uint64_t)c.height < 720ull)
    return TargetClass::PostProcessIntermediate;

  return TargetClass::Unknown;
}

struct DiscoverExcludeRange
{
  uint32_t start = 0;
  uint32_t end = 0;
};

static void FlattenActions(const rdcarray<ActionDescription> &actions,
                           std::vector<const ActionDescription *> &out)
{
  for(const ActionDescription &action : actions)
  {
    if(action.eventId != 0 && !action.IsFakeMarker())
      out.push_back(&action);
    if(!action.children.empty())
      FlattenActions(action.children, out);
  }
}

static bool IsColorWriteUsage(ResourceUsage usage)
{
  return usage == ResourceUsage::ColorTarget || usage == ResourceUsage::ResolveDst ||
         usage == ResourceUsage::CopyDst || usage == ResourceUsage::Clear;
}

static bool IsBridgeSourceUsage(ResourceUsage usage)
{
  uint32_t value = (uint32_t)usage;
  if(usage == ResourceUsage::InputTarget || usage == ResourceUsage::ResolveSrc ||
     usage == ResourceUsage::CopySrc)
    return true;
  if(value >= (uint32_t)ResourceUsage::VS_Resource &&
     value <= (uint32_t)ResourceUsage::All_Resource)
    return true;
  return false;
}

static uint32_t CountOutputSlotUses(ResourceId id,
                                    const std::vector<const ActionDescription *> &actions)
{
  if(id == ResourceId::Null())
    return 0;
  uint32_t count = 0;
  for(const ActionDescription *action : actions)
  {
    // outputs is a rdcfixedarray<ResourceId, 8>; unused slots are null ResourceId.
    for(size_t i = 0; i < action->outputs.size(); i++)
    {
      if(action->outputs[i] == id)
        count++;
    }
  }
  return count;
}

static void ScoreCandidate(DiscoverCandidate &c, const std::string &nameHint,
                           const std::string &formatHint, uint32_t widthHint,
                           uint32_t heightHint, bool preferFinalColorTarget)
{
  c.score = 0;
  c.score += (int)c.colorUsageCount;
  c.scoreReasons.push_back("color target usage count=" + std::to_string(c.colorUsageCount));

  if(c.outputSlotUsageCount > 0)
  {
    c.score += (int)c.outputSlotUsageCount * 2;
    c.scoreReasons.push_back("action output slot usage count=" +
                             std::to_string(c.outputSlotUsageCount));
  }

  uint64_t pixels = (uint64_t)c.width * (uint64_t)c.height;
  if(pixels >= 1280ull * 720ull)
  {
    c.score += 20;
    c.scoreReasons.push_back("large render target=" + std::to_string(c.width) + "x" +
                             std::to_string(c.height));
  }

  // MSAA render targets are usually pre-resolve intermediates, not the final
  // color target a camera overdraw analysis wants. Penalize them so the
  // non-MSAA resolved target wins when both are camera-color.
  if(c.msSamp > 1 || c.name.find("MSAA") != std::string::npos)
  {
    c.score -= 60;
    c.scoreReasons.push_back("msaa penalty (msSamp=" + std::to_string(c.msSamp) + ")");
  }

  // Class bonus: camera-color targets are the intended default target class.
  // Penalize post-process intermediates so small bloom mips do not win.
  if(c.targetClass == TargetClass::CameraColor)
  {
    c.score += 40;
    c.scoreReasons.push_back(std::string("target class bonus=") + TargetClassName(c.targetClass));
  }
  else if(c.targetClass == TargetClass::PostProcessIntermediate)
  {
    c.score -= 30;
    c.scoreReasons.push_back(std::string("target class penalty=") +
                             TargetClassName(c.targetClass));
  }

  if(!nameHint.empty() && c.name.find(nameHint) != std::string::npos)
  {
    c.score += 50;
    c.scoreReasons.push_back("name contains hint=" + nameHint);
  }

  if(!formatHint.empty() && c.format.find(formatHint) != std::string::npos)
  {
    c.score += 30;
    c.scoreReasons.push_back("format contains hint=" + formatHint);
  }

  if(widthHint != 0 && heightHint != 0 && c.width == widthHint && c.height == heightHint)
  {
    c.score += 50;
    c.scoreReasons.push_back("size matches hint=" + std::to_string(widthHint) + "x" +
                             std::to_string(heightHint));
  }

  if(preferFinalColorTarget && c.lastColorEvent != 0)
  {
    c.score += (int)(c.lastColorEvent / 100);
    c.scoreReasons.push_back("late color target event=" + std::to_string(c.lastColorEvent));
  }
}

// Serialize one candidate as a JSON object body (without surrounding braces).
static std::string CandidateToJson(const DiscoverCandidate &c)
{
  std::ostringstream oss;
  oss << "    \"resource_id_observed\": \"" << c.resourceIdValue << "\",\n";
  oss << "    \"texture_name\": \"" << JsonEscape(c.name) << "\",\n";
  oss << "    \"target_class\": \"" << TargetClassName(c.targetClass) << "\",\n";
  oss << "    \"size\": [" << c.width << ", " << c.height << "],\n";
  oss << "    \"ms_samp\": " << c.msSamp << ",\n";
  oss << "    \"format\": \"" << JsonEscape(c.format) << "\",\n";
  oss << "    \"first_color_event\": " << c.firstColorEvent << ",\n";
  oss << "    \"last_color_event\": " << c.lastColorEvent << ",\n";
  oss << "    \"color_usage_count\": " << c.colorUsageCount << ",\n";
  oss << "    \"output_slot_usage_count\": " << c.outputSlotUsageCount << ",\n";
  oss << "    \"score\": " << c.score << ",\n";
  oss << "    \"score_reasons\": [";
  for(size_t i = 0; i < c.scoreReasons.size(); i++)
  {
    if(i > 0)
      oss << ", ";
    oss << "\"" << JsonEscape(c.scoreReasons[i]) << "\"";
  }
  oss << "]\n";
  return oss.str();
}

struct OverdrawDiscoverCommand : public Command
{
private:
  std::string capturePath;
  std::string outputDir;
  std::string gridStr;
  std::string targetNameContains;
  std::string targetFormatContains;
  std::string targetWidthStr;
  std::string targetHeightStr;
  std::string targetClassStr;    // "camera_color" (default), "any", or another class
  std::string excludeRangesStr;    // semicolon-separated "start,end;start,end"
  bool preferFinalColorTarget = false;

public:
  OverdrawDiscoverCommand() : Command() {}

  virtual void AddOptions(cmdline::parser &parser)
  {
    parser.add<std::string>("capture", 0, "Path to the .rdc capture file", true);
    parser.add<std::string>("output-dir", 0, "Output directory for discovery files", true);
    parser.add<std::string>("grid", 0,
                            "Sample grid as WIDTHxHEIGHT or WIDTH,HEIGHT (e.g. 128x72)", false,
                            "128x72");
    parser.add<std::string>("target-name-contains", 0,
                            "Optional target texture name hint", false);
    parser.add<std::string>("target-format-contains", 0,
                            "Optional target format hint", false);
    parser.add<std::string>("target-width", 0, "Optional target texture width hint", false);
    parser.add<std::string>("target-height", 0, "Optional target texture height hint", false);
    parser.add<std::string>("target-class", 0,
                            "Target class filter: camera_color (default), any, swapchain, "
                            "gui_view_composite, depth_stencil, shadowmap, "
                            "post_process_intermediate",
                            false, "camera_color");
    parser.add<std::string>("exclude-event-range", 0,
                            "Optional excluded event range start,end; multiple ranges separated "
                            "by ';' (e.g. 0,858;3048,3236)",
                            false);
    parser.add("prefer-final-color-target", 0,
               "Prefer the latest color target candidate");
    parser.stop_at_rest(true);
  }

  virtual const char *Description()
  {
    return "Discover an overdraw target and generate a config for overdraw-sample.";
  }
  virtual bool IsInternalOnly() { return false; }
  virtual bool IsCaptureCommand() { return false; }
  virtual bool HandlesUsageManually() { return false; }

  virtual bool Parse(cmdline::parser &parser, GlobalEnvironment &)
  {
    capturePath = parser.get<std::string>("capture");
    outputDir = parser.get<std::string>("output-dir");
    gridStr = parser.get<std::string>("grid");
    if(parser.exist("target-name-contains"))
      targetNameContains = parser.get<std::string>("target-name-contains");
    if(parser.exist("target-format-contains"))
      targetFormatContains = parser.get<std::string>("target-format-contains");
    if(parser.exist("target-width"))
      targetWidthStr = parser.get<std::string>("target-width");
    if(parser.exist("target-height"))
      targetHeightStr = parser.get<std::string>("target-height");
    if(parser.exist("target-class"))
      targetClassStr = parser.get<std::string>("target-class");
    else
      targetClassStr = "camera_color";
    if(parser.exist("exclude-event-range"))
      excludeRangesStr = parser.get<std::string>("exclude-event-range");
    preferFinalColorTarget = parser.exist("prefer-final-color-target");
    return true;
  }

  virtual int Execute(const CaptureOptions &)
  {
    // Parse grid
    uint32_t gridW = 128, gridH = 72;
    if(!ParseGrid(gridStr, gridW, gridH))
      return 1;
    if(gridW == 0 || gridH == 0)
    {
      std::cerr << "Error: grid dimensions must be non-zero." << std::endl;
      return 1;
    }

    // Parse hints
    uint32_t widthHint = targetWidthStr.empty() ? 0 : (uint32_t)atoi(targetWidthStr.c_str());
    uint32_t heightHint = targetHeightStr.empty() ? 0 : (uint32_t)atoi(targetHeightStr.c_str());

    // Parse target class filter. "any"/"all" -> Unknown (no filtering). The
    // default (camera_color) keeps only camera color attachments.
    TargetClass requestedClass = ParseTargetClass(targetClassStr);

    std::vector<DiscoverExcludeRange> excludeRanges;
    if(!excludeRangesStr.empty())
    {
      if(!ParseExcludeRanges(excludeRangesStr, excludeRanges))
        return 1;
    }

    if(capturePath.empty())
    {
      std::cerr << "Error: --capture is required." << std::endl;
      return 1;
    }
    if(outputDir.empty())
    {
      std::cerr << "Error: --output-dir is required." << std::endl;
      return 1;
    }

    // Create output directory (recursive)
    {
      std::string pathSoFar;
      for(size_t i = 0; i < outputDir.size(); i++)
      {
        pathSoFar += outputDir[i];
        if(outputDir[i] == '\\' || outputDir[i] == '/')
          CreateDirectoryA(pathSoFar.c_str(), NULL);
      }
      CreateDirectoryA(outputDir.c_str(), NULL);
    }

    // ---- Open capture ----
    ICaptureFile *file = RENDERDOC_OpenCaptureFile();
    ResultDetails res = file->OpenFile(conv_str(capturePath), "rdc", NULL);
    if(res.code != ResultCode::Succeeded)
    {
      std::cerr << "Error: Couldn't open capture '" << capturePath << "': "
                << conv_str(res.Message()) << std::endl;
      file->Shutdown();
      WriteFailureReport("no_capture", "Cannot open capture file: " + capturePath,
                         std::vector<DiscoverCandidate>(), gridW, gridH, requestedClass);
      return 1;
    }

    IReplayController *renderer = NULL;
    ResultDetails openRes = {};
    rdctie(openRes, renderer) = file->OpenCapture(ReplayOptions(), NULL);
    file->Shutdown();

    if(!openRes.OK())
    {
      std::cerr << "Error: Couldn't open capture for replay '" << capturePath << "': "
                << conv_str(openRes.Message()) << std::endl;
      WriteFailureReport("discover_failed",
                         "Cannot open capture for replay: " + conv_str(openRes.Message()),
                         std::vector<DiscoverCandidate>(), gridW, gridH, requestedClass);
      return 1;
    }

    // ---- Build action list ----
    const rdcarray<ActionDescription> &rootActions = renderer->GetRootActions();
    std::vector<const ActionDescription *> actions;
    FlattenActions(rootActions, actions);

    rdcarray<TextureDescription> textures = renderer->GetTextures();
    rdcarray<ResourceDescription> resources = renderer->GetResources();

    // Build resource id -> name lookup
    std::map<ResourceId, std::string> resNames;
    for(const ResourceDescription &rd : resources)
      resNames[rd.resourceId] = conv_str(rd.name);

    // ---- Candidate extraction ----
    std::vector<DiscoverCandidate> candidates;
    for(const TextureDescription &tex : textures)
    {
      DiscoverCandidate c;
      c.resourceId = tex.resourceId;
      c.resourceIdValue = ResourceIdToUint64(tex.resourceId);
      c.width = tex.width;
      c.height = tex.height;
      c.format = conv_str(tex.format.Name());
      c.msSamp = tex.msSamp;

      std::map<ResourceId, std::string>::iterator nit = resNames.find(tex.resourceId);
      if(nit != resNames.end())
        c.name = nit->second;

      rdcarray<EventUsage> usages = renderer->GetUsage(tex.resourceId);
      for(const EventUsage &usage : usages)
      {
        if(IsColorWriteUsage(usage.usage))
        {
          if(c.firstColorEvent == 0 || usage.eventId < c.firstColorEvent)
            c.firstColorEvent = usage.eventId;
          if(usage.eventId > c.lastColorEvent)
            c.lastColorEvent = usage.eventId;
          c.colorUsageCount++;
        }
      }

      c.outputSlotUsageCount = CountOutputSlotUses(tex.resourceId, actions);

      if(c.colorUsageCount > 0)
      {
        c.targetClass = ClassifyTarget(c);
        candidates.push_back(c);
      }
    }

    renderer->Shutdown();

    if(candidates.empty())
    {
      std::cerr << "Error: no texture with color target writes was found in the capture."
                << std::endl;
      WriteFailureReport("no_candidates",
                         "no texture has color target writes; capture may not contain a "
                         "compatible render target",
                         candidates, gridW, gridH, requestedClass);
      return 1;
    }

    // ---- Class filter ----
    // When a specific class is requested (default: camera_color), drop any
    // candidate whose class does not match. Keep the unfiltered list for the
    // audit report so users can see what was rejected.
    std::vector<DiscoverCandidate> allCandidates = candidates;
    if(requestedClass != TargetClass::Unknown)
    {
      std::vector<DiscoverCandidate> filtered;
      for(size_t i = 0; i < candidates.size(); i++)
      {
        if(candidates[i].targetClass == requestedClass)
          filtered.push_back(candidates[i]);
      }
      if(filtered.empty())
      {
        std::cerr << "Error: no candidate matched target class '"
                  << TargetClassName(requestedClass) << "'; see discover_report.json for all "
                  << allCandidates.size() << " candidates." << std::endl;
        WriteFailureReport("no_candidates",
                           "no candidate matched target class '" +
                               std::string(TargetClassName(requestedClass)) +
                               "'; pass --target-class any or a different class",
                           allCandidates, gridW, gridH, requestedClass);
        return 1;
      }
      candidates = filtered;
    }

    // ---- Score ----
    for(size_t i = 0; i < candidates.size(); i++)
    {
      ScoreCandidate(candidates[i], targetNameContains, targetFormatContains, widthHint,
                     heightHint, preferFinalColorTarget);
    }

    // ---- Sort: score desc, then lastColorEvent desc, then resourceId asc ----
    std::sort(candidates.begin(), candidates.end(),
              [](const DiscoverCandidate &a, const DiscoverCandidate &b) {
                if(a.score != b.score)
                  return a.score > b.score;
                if(a.lastColorEvent != b.lastColorEvent)
                  return a.lastColorEvent > b.lastColorEvent;
                return a.resourceIdValue < b.resourceIdValue;
              });

    // ---- Ambiguity rule ----
    bool ambiguous = false;
    if(candidates.size() >= 2)
      ambiguous = ((int)candidates[0].score - (int)candidates[1].score) < 10;

    if(ambiguous)
    {
      std::cerr << "Error: top discovery candidates are too close; pass "
                   "--target-name-contains or --target-format-contains to disambiguate."
                << std::endl;
      WriteAmbiguousReport(candidates, allCandidates, gridW, gridH, requestedClass);
      return 2;
    }

    // ---- Selected candidate ----
    DiscoverCandidate &sel = candidates[0];

    // Determine selected event id: last color-target usage event for the
    // selected texture, but cap below any user-provided exclude range that
    // starts after the first color event.
    uint32_t selectedEventId = sel.lastColorEvent;
    for(size_t i = 0; i < excludeRanges.size(); i++)
    {
      // If the last color event falls inside an excluded range, walk back to
      // the start of that range minus one.
      if(selectedEventId >= excludeRanges[i].start && selectedEventId <= excludeRanges[i].end)
      {
        if(excludeRanges[i].start > 0)
          selectedEventId = excludeRanges[i].start - 1;
      }
    }
    if(selectedEventId < sel.firstColorEvent)
      selectedEventId = sel.lastColorEvent;

    // ---- Write report and config ----
    WriteSuccessReport(sel, candidates, allCandidates, gridW, gridH, excludeRanges,
                       selectedEventId, requestedClass);

    std::cout << "Overdraw discovery complete." << std::endl;
    std::cout << "  selected resource_id_observed: " << sel.resourceIdValue << std::endl;
    std::cout << "  selected event_id: " << selectedEventId << std::endl;
    std::cout << "  selected texture: " << sel.name << std::endl;
    std::cout << "  report: " << (outputDir + "\\discover_report.json") << std::endl;
    std::cout << "  config: " << (outputDir + "\\overdraw.autodiscovered.config.json")
              << std::endl;

    return 0;
  }

private:
  bool ParseGrid(const std::string &s, uint32_t &w, uint32_t &h)
  {
    size_t sep = s.find('x');
    if(sep == std::string::npos)
      sep = s.find(',');
    if(sep == std::string::npos)
    {
      std::cerr << "Error: --grid format is WIDTHxHEIGHT or WIDTH,HEIGHT." << std::endl;
      return false;
    }
    w = (uint32_t)atoi(s.substr(0, sep).c_str());
    h = (uint32_t)atoi(s.substr(sep + 1).c_str());
    return true;
  }

  bool ParseExcludeRanges(const std::string &s, std::vector<DiscoverExcludeRange> &out)
  {
    // "start,end;start,end"
    size_t pos = 0;
    while(pos <= s.size())
    {
      size_t semi = s.find(';', pos);
      std::string token =
        (semi == std::string::npos) ? s.substr(pos) : s.substr(pos, semi - pos);
      if(!token.empty())
      {
        size_t comma = token.find(',');
        if(comma == std::string::npos)
        {
          std::cerr << "Error: --exclude-event-range token '" << token
                    << "' is not start,end." << std::endl;
          return false;
        }
        DiscoverExcludeRange r;
        r.start = (uint32_t)atoi(token.substr(0, comma).c_str());
        r.end = (uint32_t)atoi(token.substr(comma + 1).c_str());
        if(r.start > r.end)
        {
          std::cerr << "Error: --exclude-event-range token '" << token << "' start > end."
                    << std::endl;
          return false;
        }
        out.push_back(r);
      }
      if(semi == std::string::npos)
        break;
      pos = semi + 1;
    }
    return true;
  }

  void WriteSuccessReport(const DiscoverCandidate &sel,
                          const std::vector<DiscoverCandidate> &candidates,
                          const std::vector<DiscoverCandidate> &rejectedCandidates,
                          uint32_t gridW, uint32_t gridH,
                          const std::vector<DiscoverExcludeRange> &excludeRanges,
                          uint32_t selectedEventId, TargetClass requestedClass)
  {
    // ---- discover_report.json ----
    {
      std::ostringstream oss;
      oss << "{\n";
      oss << "  \"status\": \"success\",\n";
      oss << "  \"capture_path\": \"" << JsonEscape(capturePath) << "\",\n";
      oss << "  \"target_class\": \"" << TargetClassName(requestedClass) << "\",\n";
      oss << "  \"selected_index\": 0,\n";
      oss << "  \"selected\": {\n";
      // selected candidate body uses selected_event_id override
      oss << "    \"event_id\": " << selectedEventId << ",\n";
      oss << "    \"resource_id_observed\": \"" << sel.resourceIdValue << "\",\n";
      oss << "    \"texture_name\": \"" << JsonEscape(sel.name) << "\",\n";
      oss << "    \"target_class\": \"" << TargetClassName(sel.targetClass) << "\",\n";
      oss << "    \"size\": [" << sel.width << ", " << sel.height << "],\n";
      oss << "    \"ms_samp\": " << sel.msSamp << ",\n";
      oss << "    \"format\": \"" << JsonEscape(sel.format) << "\",\n";
      oss << "    \"first_color_event\": " << sel.firstColorEvent << ",\n";
      oss << "    \"last_color_event\": " << sel.lastColorEvent << ",\n";
      oss << "    \"color_usage_count\": " << sel.colorUsageCount << ",\n";
      oss << "    \"output_slot_usage_count\": " << sel.outputSlotUsageCount << ",\n";
      oss << "    \"score\": " << sel.score << ",\n";
      oss << "    \"score_reasons\": [";
      for(size_t i = 0; i < sel.scoreReasons.size(); i++)
      {
        if(i > 0)
          oss << ", ";
        oss << "\"" << JsonEscape(sel.scoreReasons[i]) << "\"";
      }
      oss << "]\n";
      oss << "  },\n";
      oss << "  \"candidates\": [\n";
      for(size_t i = 0; i < candidates.size(); i++)
      {
        oss << "  {\n" << CandidateToJson(candidates[i]) << "  }";
        if(i + 1 < candidates.size())
          oss << ",";
        oss << "\n";
      }
      oss << "  ],\n";
      oss << "  \"rejected_candidates\": [\n";
      bool firstRejected = true;
      for(size_t i = 0; i < rejectedCandidates.size(); i++)
      {
        // Skip any rejected candidate that is also in the accepted list
        // (happens when target-class is "any").
        bool inAccepted = false;
        for(size_t j = 0; j < candidates.size(); j++)
        {
          if(candidates[j].resourceIdValue == rejectedCandidates[i].resourceIdValue)
          {
            inAccepted = true;
            break;
          }
        }
        if(inAccepted)
          continue;
        if(!firstRejected)
          oss << ",\n";
        oss << "  {\n" << CandidateToJson(rejectedCandidates[i]) << "  }";
        firstRejected = false;
      }
      if(!firstRejected)
        oss << "\n";
      oss << "  ]\n";
      oss << "}\n";
      WriteFileContent(outputDir + "\\discover_report.json", oss.str());
    }

    // ---- overdraw.autodiscovered.config.json ----
    {
      // Derive a short texture_name_contains from the selected name by taking
      // the leading identifier portion up to the first dimension marker.
      std::string nameContains = sel.name;
      // If the user supplied a name hint, prefer it for reproducibility.
      if(!targetNameContains.empty())
        nameContains = targetNameContains;
      else
      {
        // Trim to the substring before the first "_<digits>x<digits>" if present
        size_t cut = std::string::npos;
        for(size_t i = 0; i + 1 < nameContains.size(); i++)
        {
          if(nameContains[i] == '_' && nameContains[i + 1] >= '0' && nameContains[i + 1] <= '9')
          {
            cut = i;
            break;
          }
        }
        if(cut != std::string::npos)
          nameContains = nameContains.substr(0, cut);
        if(nameContains.empty())
          nameContains = sel.name;
      }

      std::string formatContains = targetFormatContains.empty() ? sel.format : targetFormatContains;

      std::ostringstream oss;
      oss << "{\n";
      oss << "  \"metric\": \"sampled_pixel_history_overdraw\",\n";
      oss << "  \"sample_grid\": [" << gridW << ", " << gridH << "],\n";
      oss << "  \"target\": {\n";
      oss << "    \"event_id\": " << selectedEventId << ",\n";
      oss << "    \"texture_name_contains\": \"" << JsonEscape(nameContains) << "\",\n";
      oss << "    \"resource_id_observed\": \"" << sel.resourceIdValue << "\",\n";
      oss << "    \"size\": [" << sel.width << ", " << sel.height << "],\n";
      oss << "    \"format_contains\": \"" << JsonEscape(formatContains) << "\"\n";
      oss << "  },\n";
      oss << "  \"include_ranges\": {\n";
      oss << "    \"AutoColorTargetWrites\": [" << sel.firstColorEvent << ", "
          << selectedEventId << "]\n";
      oss << "  },\n";
      oss << "  \"exclude_ranges\": {";
      for(size_t i = 0; i < excludeRanges.size(); i++)
      {
        if(i > 0)
          oss << ", ";
        oss << "\"AutoExcluded-" << i << "\": [" << excludeRanges[i].start << ", "
            << excludeRanges[i].end << "]";
      }
      oss << "}\n";
      oss << "}\n";
      WriteFileContent(outputDir + "\\overdraw.autodiscovered.config.json", oss.str());
    }
  }

  void WriteAmbiguousReport(const std::vector<DiscoverCandidate> &candidates,
                            const std::vector<DiscoverCandidate> &rejectedCandidates,
                            uint32_t gridW, uint32_t gridH, TargetClass requestedClass)
  {
    std::ostringstream oss;
    oss << "{\n";
    oss << "  \"status\": \"ambiguous\",\n";
    oss << "  \"capture_path\": \"" << JsonEscape(capturePath) << "\",\n";
    oss << "  \"target_class\": \"" << TargetClassName(requestedClass) << "\",\n";
    oss << "  \"error\": \"top candidates are too close; pass --target-name-contains or "
            "--target-format-contains to disambiguate\",\n";
    oss << "  \"sample_grid\": [" << gridW << ", " << gridH << "],\n";
    oss << "  \"candidates\": [\n";
    for(size_t i = 0; i < candidates.size(); i++)
    {
      oss << "  {\n" << CandidateToJson(candidates[i]) << "  }";
      if(i + 1 < candidates.size())
        oss << ",";
      oss << "\n";
    }
    oss << "  ]\n";
    oss << "}\n";
    WriteFileContent(outputDir + "\\discover_report.json", oss.str());
  }

  void WriteFailureReport(const std::string &status, const std::string &errorMsg,
                          const std::vector<DiscoverCandidate> &candidates, uint32_t gridW,
                          uint32_t gridH, TargetClass requestedClass)
  {
    std::ostringstream oss;
    oss << "{\n";
    oss << "  \"status\": \"" << JsonEscape(status) << "\",\n";
    oss << "  \"capture_path\": \"" << JsonEscape(capturePath) << "\",\n";
    oss << "  \"target_class\": \"" << TargetClassName(requestedClass) << "\",\n";
    oss << "  \"error\": \"" << JsonEscape(errorMsg) << "\",\n";
    oss << "  \"sample_grid\": [" << gridW << ", " << gridH << "],\n";
    oss << "  \"candidates\": [\n";
    for(size_t i = 0; i < candidates.size(); i++)
    {
      oss << "  {\n" << CandidateToJson(candidates[i]) << "  }";
      if(i + 1 < candidates.size())
        oss << ",";
      oss << "\n";
    }
    oss << "  ]\n";
    oss << "}\n";
    WriteFileContent(outputDir + "\\discover_report.json", oss.str());
  }
};

// ---------------------------------------------------------------------------
// OverdrawDiscoverDualCommand
//
// Discovers two independent overdraw targets for captures that render a
// low-resolution 3D scene before a high-resolution StageCameraUI pass.
// ---------------------------------------------------------------------------

struct ActionRange
{
  uint32_t startEvent = 0;
  uint32_t endEvent = 0;
};

struct DiscoveredTarget
{
  std::string role;
  ResourceId resourceId;
  uint64_t resourceIdValue = 0;
  std::string name;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t msSamp = 1;
  std::string format;
  uint32_t eventStart = 0;
  uint32_t eventEnd = 0;
};

struct BridgeInfo
{
  uint32_t eventStart = 0;
  uint32_t eventEnd = 0;
  ResourceId source;
  ResourceId destination;
  uint64_t sourceValue = 0;
  uint64_t destinationValue = 0;
  std::string actionName;
  bool countedAsOverdraw = false;
};

static bool ParseGridString(const std::string &s, uint32_t &w, uint32_t &h)
{
  size_t sep = s.find('x');
  if(sep == std::string::npos)
    sep = s.find(',');
  if(sep == std::string::npos)
    return false;
  w = (uint32_t)atoi(s.substr(0, sep).c_str());
  h = (uint32_t)atoi(s.substr(sep + 1).c_str());
  return w != 0 && h != 0;
}

static void EnsureDirectoryRecursive(const std::string &dir)
{
  std::string pathSoFar;
  for(size_t i = 0; i < dir.size(); i++)
  {
    pathSoFar += dir[i];
    if(dir[i] == '\\' || dir[i] == '/')
      CreateDirectoryA(pathSoFar.c_str(), NULL);
  }
  CreateDirectoryA(dir.c_str(), NULL);
}

static std::string ActionName(const ActionDescription &action, const SDFile &structuredFile)
{
  return conv_str(action.GetName(structuredFile));
}

static void FlattenActionSubtree(const ActionDescription &root,
                                 std::vector<const ActionDescription *> &out)
{
  if(root.eventId != 0 && !root.IsFakeMarker())
    out.push_back(&root);
  for(const ActionDescription &child : root.children)
    FlattenActionSubtree(child, out);
}

static const ActionDescription *FindActionByName(const rdcarray<ActionDescription> &actions,
                                                 const SDFile &structuredFile,
                                                 const std::string &needle)
{
  for(const ActionDescription &action : actions)
  {
    std::string name = ActionName(action, structuredFile);
    if(name.find(needle) != std::string::npos)
      return &action;

    if(!action.children.empty())
    {
      const ActionDescription *found = FindActionByName(action.children, structuredFile, needle);
      if(found)
        return found;
    }
  }
  return NULL;
}

static const ActionDescription *FindActionByEventId(
    const std::vector<const ActionDescription *> &actions, uint32_t eventId)
{
  for(const ActionDescription *action : actions)
  {
    if(action->eventId == eventId)
      return action;
  }
  return NULL;
}

static ActionRange ComputeActionRange(const std::vector<const ActionDescription *> &actions)
{
  ActionRange range;
  for(const ActionDescription *action : actions)
  {
    if(action->eventId == 0)
      continue;
    if(range.startEvent == 0 || action->eventId < range.startEvent)
      range.startEvent = action->eventId;
    if(action->eventId > range.endEvent)
      range.endEvent = action->eventId;
  }
  return range;
}

static bool FillTargetMetadata(DiscoveredTarget &target,
                               const rdcarray<TextureDescription> &textures,
                               const rdcarray<ResourceDescription> &resources)
{
  for(const TextureDescription &tex : textures)
  {
    if(tex.resourceId == target.resourceId)
    {
      target.resourceIdValue = ResourceIdToUint64(tex.resourceId);
      target.width = tex.width;
      target.height = tex.height;
      target.msSamp = tex.msSamp;
      target.format = conv_str(tex.format.Name());
      break;
    }
  }
  for(const ResourceDescription &res : resources)
  {
    if(res.resourceId == target.resourceId)
    {
      target.name = conv_str(res.name);
      break;
    }
  }
  return target.resourceId != ResourceId() && target.width != 0 && target.height != 0;
}

static std::map<ResourceId, uint32_t>
CountOutputsInActions(const std::vector<const ActionDescription *> &actions)
{
  std::map<ResourceId, uint32_t> counts;
  for(const ActionDescription *action : actions)
  {
    for(size_t i = 0; i < action->outputs.size(); i++)
    {
      ResourceId id = action->outputs[i];
      if(id != ResourceId())
        counts[id]++;
    }
  }
  return counts;
}

static bool SelectDominantOutputTarget(const std::map<ResourceId, uint32_t> &counts,
                                       ResourceId &selected, uint32_t &selectedCount)
{
  selected = ResourceId();
  selectedCount = 0;
  bool tie = false;
  for(std::map<ResourceId, uint32_t>::const_iterator it = counts.begin(); it != counts.end(); ++it)
  {
    if(it->second > selectedCount)
    {
      selected = it->first;
      selectedCount = it->second;
      tie = false;
    }
    else if(it->second == selectedCount && selectedCount != 0)
    {
      tie = true;
    }
  }
  return selected != ResourceId() && !tie;
}

static bool FindBridgeToHighTarget(const std::vector<const ActionDescription *> &actions,
                                   const SDFile &structuredFile, ResourceId highTarget,
                                   uint32_t beforeEvent, BridgeInfo &bridge)
{
  for(size_t i = actions.size(); i > 0; i--)
  {
    const ActionDescription *action = actions[i - 1];
    if(action->eventId >= beforeEvent)
      continue;
    if(action->copyDestination == highTarget && action->copySource != ResourceId())
    {
      bridge.eventStart = action->eventId;
      bridge.eventEnd = action->eventId;
      bridge.source = action->copySource;
      bridge.destination = action->copyDestination;
      bridge.sourceValue = ResourceIdToUint64(action->copySource);
      bridge.destinationValue = ResourceIdToUint64(action->copyDestination);
      bridge.actionName = ActionName(*action, structuredFile);
      bridge.countedAsOverdraw = false;
      return true;
    }
  }
  return false;
}

static bool FindPreStageWritesToHighTarget(IReplayController *renderer,
                                           const std::vector<const ActionDescription *> &actions,
                                           const SDFile &structuredFile, ResourceId highTarget,
                                           uint32_t beforeEvent, BridgeInfo &bridge)
{
  uint32_t firstEvent = 0;
  uint32_t lastEvent = 0;
  rdcarray<EventUsage> usages = renderer->GetUsage(highTarget);
  for(const EventUsage &usage : usages)
  {
    if(usage.eventId >= beforeEvent)
      continue;
    if(IsColorWriteUsage(usage.usage))
    {
      if(firstEvent == 0 || usage.eventId < firstEvent)
        firstEvent = usage.eventId;
      if(usage.eventId > lastEvent)
        lastEvent = usage.eventId;
    }
  }
  if(firstEvent == 0 || lastEvent == 0)
    return false;

  // Copy/blit metadata is preferred for a full bridge range. This fallback is
  // only a bridge anchor, so use the last pre-stage write to avoid unrelated
  // earlier high-target touches truncating the low-resolution range.
  bridge.eventStart = lastEvent;
  bridge.eventEnd = lastEvent;
  bridge.destination = highTarget;
  bridge.destinationValue = ResourceIdToUint64(highTarget);
  const ActionDescription *action = FindActionByEventId(actions, lastEvent);
  if(action)
    bridge.actionName = ActionName(*action, structuredFile);
  if(bridge.actionName.empty())
    bridge.actionName = "pre-stage-high-target-write-fallback";
  bridge.countedAsOverdraw = false;
  return true;
}

static bool ComputeColorWriteRange(IReplayController *renderer, ResourceId target, uint32_t beforeEvent,
                                   uint32_t &firstEvent, uint32_t &lastEvent)
{
  firstEvent = 0;
  lastEvent = 0;
  rdcarray<EventUsage> usages = renderer->GetUsage(target);
  for(const EventUsage &usage : usages)
  {
    if(usage.eventId >= beforeEvent)
      continue;
    if(IsColorWriteUsage(usage.usage))
    {
      if(firstEvent == 0 || usage.eventId < firstEvent)
        firstEvent = usage.eventId;
      if(usage.eventId > lastEvent)
        lastEvent = usage.eventId;
    }
  }
  return firstEvent != 0 && lastEvent != 0;
}

static uint32_t ComputeColorWriteStats(IReplayController *renderer, ResourceId target,
                                       uint32_t beforeEvent, uint32_t &firstEvent,
                                       uint32_t &lastEvent)
{
  firstEvent = 0;
  lastEvent = 0;
  uint32_t count = 0;
  rdcarray<EventUsage> usages = renderer->GetUsage(target);
  for(const EventUsage &usage : usages)
  {
    if(usage.eventId >= beforeEvent)
      continue;
    if(IsColorWriteUsage(usage.usage))
    {
      if(firstEvent == 0 || usage.eventId < firstEvent)
        firstEvent = usage.eventId;
      if(usage.eventId > lastEvent)
        lastEvent = usage.eventId;
      count++;
    }
  }
  return count;
}

static bool HasBridgeSourceUsageInRange(IReplayController *renderer, ResourceId target,
                                        uint32_t startEvent, uint32_t endEvent)
{
  if(startEvent == 0 || endEvent == 0)
    return false;
  rdcarray<EventUsage> usages = renderer->GetUsage(target);
  for(const EventUsage &usage : usages)
  {
    if(usage.eventId >= startEvent && usage.eventId <= endEvent &&
       IsBridgeSourceUsage(usage.usage))
      return true;
  }
  return false;
}

static std::string TextureNameContainsForConfig(const std::string &name)
{
  std::string nameContains = name;
  size_t cut = std::string::npos;
  for(size_t i = 0; i + 1 < nameContains.size(); i++)
  {
    if(nameContains[i] == '_' && nameContains[i + 1] >= '0' && nameContains[i + 1] <= '9')
    {
      cut = i;
      break;
    }
  }
  if(cut != std::string::npos)
    nameContains = nameContains.substr(0, cut);
  return nameContains.empty() ? name : nameContains;
}

static std::string TargetJsonBody(const DiscoveredTarget &target)
{
  std::ostringstream oss;
  oss << "      \"resource_id\": \"" << ResourceIdToString(target.resourceId) << "\",\n";
  oss << "      \"resource_id_observed\": \"" << target.resourceIdValue << "\",\n";
  oss << "      \"texture_name\": \"" << JsonEscape(target.name) << "\",\n";
  oss << "      \"size\": [" << target.width << ", " << target.height << "],\n";
  oss << "      \"ms_samp\": " << target.msSamp << ",\n";
  oss << "      \"format\": \"" << JsonEscape(target.format) << "\",\n";
  oss << "      \"event_start\": " << target.eventStart << ",\n";
  oss << "      \"event_end\": " << target.eventEnd << "\n";
  return oss.str();
}

static std::string BridgeJsonBody(const BridgeInfo &bridge)
{
  std::ostringstream oss;
  oss << "    \"source_result\": \"low3d\",\n";
  oss << "    \"destination_result\": \"stage_camera_ui\",\n";
  oss << "    \"source_resource_id\": \"" << ResourceIdToString(bridge.source) << "\",\n";
  oss << "    \"source_resource_id_observed\": \"" << bridge.sourceValue << "\",\n";
  oss << "    \"destination_resource_id\": \"" << ResourceIdToString(bridge.destination) << "\",\n";
  oss << "    \"destination_resource_id_observed\": \"" << bridge.destinationValue << "\",\n";
  oss << "    \"event_start\": " << bridge.eventStart << ",\n";
  oss << "    \"event_end\": " << bridge.eventEnd << ",\n";
  oss << "    \"action_name\": \"" << JsonEscape(bridge.actionName) << "\",\n";
  oss << "    \"counted_as_overdraw\": " << (bridge.countedAsOverdraw ? "true" : "false")
      << "\n";
  return oss.str();
}

static std::string LowCandidateJson(const DiscoveredTarget &target)
{
  std::ostringstream oss;
  oss << "    {\n";
  oss << TargetJsonBody(target);
  oss << "    }";
  return oss.str();
}

struct OverdrawDiscoverDualCommand : public Command
{
private:
  std::string capturePath;
  std::string outputDir;
  std::string gridStr;
  std::string stageMarkerName =
      "UniversalRenderPipeline.RenderSingleCameraInternal: Stage Camera";

public:
  OverdrawDiscoverDualCommand() : Command() {}

  virtual void AddOptions(cmdline::parser &parser)
  {
    parser.add<std::string>("capture", 0, "Path to the .rdc capture file", true);
    parser.add<std::string>("output-dir", 0, "Output directory for dual discovery files", true);
    parser.add<std::string>("grid", 0, "Sample grid as WIDTHxHEIGHT or WIDTH,HEIGHT", false,
                            "128x72");
    parser.add<std::string>("stage-marker", 0, "Stage Camera marker name", false,
                            stageMarkerName);
    parser.stop_at_rest(true);
  }

  virtual const char *Description()
  {
    return "Discover low-resolution 3D and high-resolution StageCameraUI overdraw targets.";
  }
  virtual bool IsInternalOnly() { return false; }
  virtual bool IsCaptureCommand() { return false; }
  virtual bool HandlesUsageManually() { return false; }

  virtual bool Parse(cmdline::parser &parser, GlobalEnvironment &)
  {
    capturePath = parser.get<std::string>("capture");
    outputDir = parser.get<std::string>("output-dir");
    gridStr = parser.get<std::string>("grid");
    if(parser.exist("stage-marker"))
      stageMarkerName = parser.get<std::string>("stage-marker");
    return true;
  }

  virtual int Execute(const CaptureOptions &)
  {
    uint32_t gridW = 128, gridH = 72;
    if(!ParseGridString(gridStr, gridW, gridH))
    {
      std::cerr << "Error: --grid format is WIDTHxHEIGHT or WIDTH,HEIGHT." << std::endl;
      return 1;
    }

    EnsureDirectoryRecursive(outputDir);

    ICaptureFile *file = RENDERDOC_OpenCaptureFile();
    ResultDetails res = file->OpenFile(conv_str(capturePath), "rdc", NULL);
    if(res.code != ResultCode::Succeeded)
    {
      std::string msg = "Cannot open capture file: " + capturePath;
      std::cerr << "Error: " << msg << ": " << conv_str(res.Message()) << std::endl;
      file->Shutdown();
      WriteFailure("no_capture", msg, gridW, gridH);
      return 1;
    }

    IReplayController *renderer = NULL;
    ResultDetails openRes = {};
    rdctie(openRes, renderer) = file->OpenCapture(ReplayOptions(), NULL);
    file->Shutdown();

    if(!openRes.OK())
    {
      std::string msg = "Cannot open capture for replay: " + conv_str(openRes.Message());
      std::cerr << "Error: " << msg << std::endl;
      WriteFailure("discover_failed", msg, gridW, gridH);
      return 1;
    }

    const SDFile &structuredFile = renderer->GetStructuredFile();
    const rdcarray<ActionDescription> &rootActions = renderer->GetRootActions();
    const ActionDescription *stageMarker =
        FindActionByName(rootActions, structuredFile, stageMarkerName);
    if(!stageMarker)
    {
      renderer->Shutdown();
      WriteFailure("stage_marker_not_found", "Stage Camera marker was not found", gridW, gridH);
      return 1;
    }

    std::vector<const ActionDescription *> stageActions;
    FlattenActionSubtree(*stageMarker, stageActions);
    ActionRange stageRange = ComputeActionRange(stageActions);
    if(stageRange.startEvent == 0 || stageRange.endEvent == 0)
    {
      renderer->Shutdown();
      WriteFailure("stage_marker_empty", "Stage Camera marker has no concrete child actions", gridW,
                   gridH);
      return 1;
    }

    rdcarray<TextureDescription> textures = renderer->GetTextures();
    rdcarray<ResourceDescription> resources = renderer->GetResources();

    std::map<ResourceId, uint32_t> stageOutputCounts = CountOutputsInActions(stageActions);
    ResourceId highResource;
    uint32_t highOutputCount = 0;
    if(!SelectDominantOutputTarget(stageOutputCounts, highResource, highOutputCount))
    {
      renderer->Shutdown();
      WriteFailure("ambiguous_stage_camera_target",
                   "Stage Camera subtree did not contain one dominant color output", gridW, gridH);
      return 2;
    }

    DiscoveredTarget high;
    high.role = "stage_camera_ui";
    high.resourceId = highResource;
    high.eventStart = stageRange.startEvent;
    high.eventEnd = stageRange.endEvent;
    if(!FillTargetMetadata(high, textures, resources))
    {
      renderer->Shutdown();
      WriteFailure("stage_camera_target_metadata_missing",
                   "Stage Camera output target metadata is unavailable", gridW, gridH);
      return 1;
    }

    std::vector<const ActionDescription *> allActions;
    FlattenActions(rootActions, allActions);

    BridgeInfo bridge;
    bool bridgeFound =
        FindBridgeToHighTarget(allActions, structuredFile, high.resourceId, stageRange.startEvent,
                               bridge);
    if(!bridgeFound)
    {
      bridge.destination = high.resourceId;
      bridge.destinationValue = high.resourceIdValue;
      bridge.countedAsOverdraw = false;

      const ActionDescription *bridgeMarker =
          FindActionByName(rootActions, structuredFile, "UISplatBlit");
      if(bridgeMarker)
      {
        std::vector<const ActionDescription *> bridgeActions;
        FlattenActionSubtree(*bridgeMarker, bridgeActions);
        ActionRange bridgeRange = ComputeActionRange(bridgeActions);
        if(bridgeRange.startEvent != 0 && bridgeRange.endEvent != 0 &&
           bridgeRange.endEvent < stageRange.startEvent)
        {
          bridge.eventStart = bridgeRange.startEvent;
          bridge.eventEnd = bridgeRange.endEvent;
          bridge.actionName = "UISplatBlit";
        }
      }

      if(bridge.eventStart == 0 || bridge.eventEnd == 0)
        FindPreStageWritesToHighTarget(renderer, allActions, structuredFile, high.resourceId,
                                       stageRange.startEvent, bridge);
    }

    DiscoveredTarget low;
    low.role = "low3d";
    std::vector<DiscoveredTarget> lowCandidates;

    if(bridgeFound)
    {
      low.resourceId = bridge.source;
      if(!FillTargetMetadata(low, textures, resources))
      {
        renderer->Shutdown();
        WriteFailure("low3d_target_metadata_missing",
                     "Bridge source target metadata is unavailable", gridW, gridH);
        return 1;
      }
    }
    else
    {
      std::vector<DiscoveredTarget> cameraColorCandidates;
      std::map<ResourceId, uint32_t> colorWriteCounts;
      for(const TextureDescription &tex : textures)
      {
        DiscoveredTarget candidate;
        candidate.role = "low3d_candidate";
        candidate.resourceId = tex.resourceId;
        if(!FillTargetMetadata(candidate, textures, resources))
          continue;
        if(candidate.width >= high.width || candidate.height >= high.height)
          continue;

        DiscoverCandidate classified;
        classified.name = candidate.name;
        classified.width = candidate.width;
        classified.height = candidate.height;
        classified.format = candidate.format;
        classified.msSamp = candidate.msSamp;
        if(ClassifyTarget(classified) != TargetClass::CameraColor)
          continue;

        uint32_t firstEvent = 0;
        uint32_t lastEvent = 0;
        uint32_t colorWriteCount =
            ComputeColorWriteStats(renderer, candidate.resourceId, stageRange.startEvent,
                                   firstEvent, lastEvent);
        if(colorWriteCount == 0)
          continue;
        candidate.eventStart = firstEvent;
        candidate.eventEnd = lastEvent;
        cameraColorCandidates.push_back(candidate);
        colorWriteCounts[candidate.resourceId] = colorWriteCount;
      }

      if(bridge.eventStart != 0 && bridge.eventEnd != 0)
      {
        std::vector<DiscoveredTarget> bridgeSourceCandidates;
        for(size_t i = 0; i < cameraColorCandidates.size(); i++)
        {
          if(HasBridgeSourceUsageInRange(renderer, cameraColorCandidates[i].resourceId,
                                        bridge.eventStart, bridge.eventEnd))
            bridgeSourceCandidates.push_back(cameraColorCandidates[i]);
        }

        if(bridgeSourceCandidates.size() == 1)
        {
          lowCandidates = bridgeSourceCandidates;
          for(size_t hop = 0; hop < 8 && lowCandidates.size() == 1; hop++)
          {
            DiscoveredTarget bridgeSource = lowCandidates[0];
            uint32_t bridgeSourceWrites = colorWriteCounts[bridgeSource.resourceId];
            if(bridgeSourceWrites != 1 || bridgeSource.eventStart == 0)
              break;

            std::vector<DiscoveredTarget> upstreamCandidates;
            for(size_t i = 0; i < cameraColorCandidates.size(); i++)
            {
              if(cameraColorCandidates[i].resourceId == bridgeSource.resourceId)
                continue;
              if(HasBridgeSourceUsageInRange(renderer, cameraColorCandidates[i].resourceId,
                                            bridgeSource.eventStart, bridgeSource.eventEnd))
                upstreamCandidates.push_back(cameraColorCandidates[i]);
            }
            if(upstreamCandidates.size() == 1)
              lowCandidates = upstreamCandidates;
            else
              break;
          }
        }
        else
        {
          lowCandidates = bridgeSourceCandidates;
        }
      }

      if(lowCandidates.empty())
        lowCandidates = cameraColorCandidates;

      if(lowCandidates.size() != 1)
      {
        renderer->Shutdown();
        WriteAmbiguousLowReport(lowCandidates, high, gridW, gridH);
        return 2;
      }
      low = lowCandidates[0];
      bridge.source = low.resourceId;
      bridge.sourceValue = low.resourceIdValue;
      bridge.destination = high.resourceId;
      bridge.destinationValue = high.resourceIdValue;
      if(bridge.actionName.empty())
        bridge.actionName = "pre-stage-output-fallback";
      if(bridge.eventStart == 0 || bridge.eventEnd == 0)
      {
        bridge.eventStart = low.eventEnd;
        bridge.eventEnd = low.eventEnd;
      }
    }

    uint32_t lowCutoff = bridge.eventStart != 0 ? bridge.eventStart : stageRange.startEvent;
    if(!ComputeColorWriteRange(renderer, low.resourceId, lowCutoff, low.eventStart, low.eventEnd))
    {
      renderer->Shutdown();
      WriteFailure("low3d_target_has_no_color_writes",
                   "Selected low3d target has no color writes before the bridge/stage range", gridW,
                   gridH);
      return 1;
    }

    renderer->Shutdown();

    if(low.resourceId == high.resourceId || low.width >= high.width || low.height >= high.height ||
       low.eventStart == 0 || low.eventEnd == 0)
    {
      WriteFailure("invalid_low3d_target",
                   "Selected low3d target is not a distinct smaller pre-stage color target", gridW,
                   gridH);
      return 1;
    }

    WriteOutputs(low, high, bridge, gridW, gridH);

    std::cout << "Dual overdraw discovery complete." << std::endl;
    std::cout << "  low3d resource_id_observed: " << low.resourceIdValue << std::endl;
    std::cout << "  stage_camera_ui resource_id_observed: " << high.resourceIdValue << std::endl;
    std::cout << "  manifest: " << (outputDir + "\\dual_manifest.json") << std::endl;
    return 0;
  }

private:
  void WriteFailure(const std::string &status, const std::string &errorMsg, uint32_t gridW,
                    uint32_t gridH)
  {
    std::ostringstream oss;
    oss << "{\n";
    oss << "  \"status\": \"" << JsonEscape(status) << "\",\n";
    oss << "  \"capture_path\": \"" << JsonEscape(capturePath) << "\",\n";
    oss << "  \"sample_grid\": [" << gridW << ", " << gridH << "],\n";
    oss << "  \"stage_marker\": \"" << JsonEscape(stageMarkerName) << "\",\n";
    oss << "  \"error\": \"" << JsonEscape(errorMsg) << "\"\n";
    oss << "}\n";
    WriteFileContent(outputDir + "\\discover.dual_report.json", oss.str());
  }

  void WriteAmbiguousLowReport(const std::vector<DiscoveredTarget> &candidates,
                               const DiscoveredTarget &high, uint32_t gridW, uint32_t gridH)
  {
    std::ostringstream oss;
    oss << "{\n";
    oss << "  \"status\": \"ambiguous_low3d_target\",\n";
    oss << "  \"capture_path\": \"" << JsonEscape(capturePath) << "\",\n";
    oss << "  \"sample_grid\": [" << gridW << ", " << gridH << "],\n";
    oss << "  \"stage_marker\": \"" << JsonEscape(stageMarkerName) << "\",\n";
    oss << "  \"stage_camera_ui\": {\n";
    oss << TargetJsonBody(high);
    oss << "  },\n";
    oss << "  \"low3d_candidates\": [\n";
    for(size_t i = 0; i < candidates.size(); i++)
    {
      if(i > 0)
        oss << ",\n";
      oss << LowCandidateJson(candidates[i]);
    }
    if(!candidates.empty())
      oss << "\n";
    oss << "  ]\n";
    oss << "}\n";
    WriteFileContent(outputDir + "\\discover.dual_report.json", oss.str());
  }

  void WriteConfig(const std::string &path, const DiscoveredTarget &target,
                   const std::string &rangeName, uint32_t gridW, uint32_t gridH,
                   const std::string &excludeName, const ActionRange &excludeRange)
  {
    std::ostringstream oss;
    oss << "{\n";
    oss << "  \"metric\": \"sampled_pixel_history_overdraw\",\n";
    oss << "  \"sample_grid\": [" << gridW << ", " << gridH << "],\n";
    oss << "  \"target\": {\n";
    oss << "    \"event_id\": " << target.eventEnd << ",\n";
    oss << "    \"texture_name_contains\": \""
        << JsonEscape(TextureNameContainsForConfig(target.name)) << "\",\n";
    oss << "    \"resource_id_observed\": \"" << target.resourceIdValue << "\",\n";
    oss << "    \"size\": [" << target.width << ", " << target.height << "],\n";
    oss << "    \"format_contains\": \"" << JsonEscape(target.format) << "\"\n";
    oss << "  },\n";
    oss << "  \"include_ranges\": {\n";
    oss << "    \"" << JsonEscape(rangeName) << "\": [" << target.eventStart << ", "
        << target.eventEnd << "]\n";
    oss << "  },\n";
    oss << "  \"exclude_ranges\": {";
    if(!excludeName.empty() && excludeRange.startEvent != 0 && excludeRange.endEvent != 0)
    {
      oss << "\n";
      oss << "    \"" << JsonEscape(excludeName) << "\": [" << excludeRange.startEvent << ", "
          << excludeRange.endEvent << "]\n";
      oss << "  }\n";
    }
    else
    {
      oss << "}\n";
    }
    oss << "}\n";
    WriteFileContent(path, oss.str());
  }

  void WriteOutputs(const DiscoveredTarget &low, const DiscoveredTarget &high,
                    const BridgeInfo &bridge, uint32_t gridW, uint32_t gridH)
  {
    ActionRange noExclude;
    ActionRange stageExclude;
    stageExclude.startEvent = high.eventStart;
    stageExclude.endEvent = high.eventEnd;

    WriteConfig(outputDir + "\\low3d.config.json", low, "LowResolution3D", gridW, gridH,
                "StageCameraUI", stageExclude);
    WriteConfig(outputDir + "\\stage_camera_ui.config.json", high, "StageCameraUI", gridW, gridH,
                "", noExclude);

    std::ostringstream report;
    report << "{\n";
    report << "  \"status\": \"success\",\n";
    report << "  \"capture_path\": \"" << JsonEscape(capturePath) << "\",\n";
    report << "  \"sample_grid\": [" << gridW << ", " << gridH << "],\n";
    report << "  \"stage_marker\": \"" << JsonEscape(stageMarkerName) << "\",\n";
    report << "  \"low3d\": {\n";
    report << TargetJsonBody(low);
    report << "  },\n";
    report << "  \"stage_camera_ui\": {\n";
    report << TargetJsonBody(high);
    report << "  },\n";
    report << "  \"bridge\": {\n";
    report << BridgeJsonBody(bridge);
    report << "  }\n";
    report << "}\n";
    WriteFileContent(outputDir + "\\discover.dual_report.json", report.str());

    std::ostringstream manifest;
    manifest << "{\n";
    manifest << "  \"status\": \"success\",\n";
    manifest << "  \"capture_path\": \"" << JsonEscape(capturePath) << "\",\n";
    manifest << "  \"sample_grid\": [" << gridW << ", " << gridH << "],\n";
    manifest << "  \"stage_marker\": \"" << JsonEscape(stageMarkerName) << "\",\n";
    manifest << "  \"results\": {\n";
    manifest << "    \"low3d\": {\n";
    manifest << "      \"config_path\": \"low3d.config.json\",\n";
    manifest << "      \"target\": {\n";
    manifest << TargetJsonBody(low);
    manifest << "      }\n";
    manifest << "    },\n";
    manifest << "    \"stage_camera_ui\": {\n";
    manifest << "      \"config_path\": \"stage_camera_ui.config.json\",\n";
    manifest << "      \"target\": {\n";
    manifest << TargetJsonBody(high);
    manifest << "      }\n";
    manifest << "    }\n";
    manifest << "  },\n";
    manifest << "  \"bridge\": {\n";
    manifest << BridgeJsonBody(bridge);
    manifest << "  },\n";
    manifest << "  \"interpretation\": \"Do not add low3d.mean and stage_camera_ui.mean "
                "directly; they are sampled on different render targets/resolutions.\"\n";
    manifest << "}\n";
    WriteFileContent(outputDir + "\\dual_manifest.json", manifest.str());
  }
};

Command *CreateOverdrawDiscoverCommand()
{
  return new OverdrawDiscoverCommand();
}

Command *CreateOverdrawDiscoverDualCommand()
{
  return new OverdrawDiscoverDualCommand();
}
