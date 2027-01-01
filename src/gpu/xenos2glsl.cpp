// See xenos2glsl.h. The structure and the names follow tools/xenos2glsl.py; the reasons are written there.
#include "xenos2glsl.h"

#include <algorithm>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <stdexcept>
#include <vector>

namespace tmnt {
namespace {

using std::string;
using Strings = std::vector<string>;

// printf-like: each "{}" takes the next argument.
string F(const string& fmt, std::initializer_list<string> args) {
  string out;
  auto arg = args.begin();
  for (size_t i = 0; i < fmt.size(); ++i) {
    if (fmt[i] == '{' && i + 1 < fmt.size() && fmt[i + 1] == '}' && arg != args.end()) {
      out += *arg++;
      ++i;
    } else {
      out += fmt[i];
    }
  }
  return out;
}
string N(long long v) { return std::to_string(v); }

string Strip(const string& s) {
  const size_t a = s.find_first_not_of(" \t\r\n");
  if (a == string::npos) return "";
  return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}
Strings Split(const string& s, char sep) {
  Strings out;
  size_t a = 0;
  for (size_t b; (b = s.find(sep, a)) != string::npos; a = b + 1) out.push_back(s.substr(a, b - a));
  out.push_back(s.substr(a));
  return out;
}
Strings Parts(const string& s) {  // [p.strip() for p in s.split(',')]
  Strings out = Split(s, ',');
  for (string& p : out) p = Strip(p);
  return out;
}
Strings Words(const string& s) {
  Strings out;
  size_t a = 0;
  while ((a = s.find_first_not_of(" \t", a)) != string::npos) {
    size_t b = s.find_first_of(" \t", a);
    if (b == string::npos) b = s.size();
    out.push_back(s.substr(a, b - a));
    a = b;
  }
  return out;
}
bool Starts(const string& s, const char* p) { return s.rfind(p, 0) == 0; }
std::map<string, string> KeyValues(const Strings& parts, size_t from) {
  std::map<string, string> kv;
  for (size_t i = from; i < parts.size(); ++i) {
    const size_t eq = parts[i].find('=');
    if (eq == string::npos) throw std::runtime_error("unexpected fetch attribute " + parts[i]);
    kv[parts[i].substr(0, eq)] = parts[i].substr(eq + 1);
  }
  return kv;
}
string Get(const std::map<string, string>& kv, const char* key, const char* fallback) {
  auto it = kv.find(key);
  return it == kv.end() ? fallback : it->second;
}

const std::set<string> kVectorOps = {"add", "mul", "max", "min", "seq", "sgt", "sge", "sne", "frc", "trunc", "floor",
    "mad", "cndeq", "cndge", "cndgt", "dp4", "dp3", "dp2add", "max4", "setp_eq_push", "setp_ne_push", "setp_gt_push",
    "setp_ge_push", "kill_eq", "kill_gt", "kill_ge", "kill_ne", "dst", "cube", "maxa"};
const std::set<string> kScalarOps = {"adds", "adds_prev", "muls", "muls_prev", "muls_prev2", "maxs", "mins", "seqs",
    "sgts", "sges", "snes", "frcs", "truncs", "floors", "exp", "logc", "log", "rcpc", "rcpf", "rcp", "rsqc", "rsqf",
    "rsq", "maxas", "maxasf", "subs", "subs_prev", "setp_eq", "setp_ne", "setp_gt", "setp_ge", "setp_inv",
    "setp_pop", "setp_clr", "setp_rstr", "kills_eq", "kills_gt", "kills_ge", "kills_ne", "kills_one", "sqrt",
    "mulsc", "addsc", "subsc", "sin", "cos", "retain_prev"};
const std::set<string> kTwoComponentScalar = {"adds", "muls", "maxs", "mins", "subs", "maxas", "maxasf"};
const std::set<string> kTwoOperandScalar = {"mulsc", "addsc", "subsc"};

using Comps = std::vector<char>;  // per destination component: the source char, 0 = not written
struct Result {
  string target;
  Comps comps;
};
struct AluPart {
  string op;
  bool sat = false;
  string res;
  Strings ops;
};
struct Attr {
  int slot = 0, offset = 0, location = 0;
  string format;
  bool instance = false;  // instanced shaders: fetched by index / N
};
struct Block {
  int index = 0;
  string kind;  // exec, jmp, nop, loop, endloop
  bool end = false;
  std::optional<bool> pred;
  string cond;
  int target = 0, loop = 0;
  Strings stmts;
};

struct Translator {
  const string& text;
  const bool vertex;
  const string& name;
  const bool instanced;

  bool computed_index = false;
  bool cur_instance = false;  // instanced: the last full fetch indexes by index / N (else index mod N)
  std::map<std::pair<int, char>, string> last_op;
  Strings body;
  std::vector<Attr> attrs;
  std::map<int, string> textures;
  int max_reg = -1;
  std::set<int> reads_before_write;
  std::map<int, std::set<char>> written;
  std::set<string> exports;
  bool has_jump = false, has_loop = false, uses_a0 = false, uses_cube = false, uses_lod = false;
  std::set<int> tex_sizes;
  int cur_slot = 0, stride_words = 0, tmp = 0;
  string extra_pred, extra_kill;

  [[noreturn]] void Err(const string& msg, const string& line = "") {
    throw std::runtime_error(msg + (line.empty() ? "" : "\n  " + line));
  }

  void ReadReg(int idx, const string& comps) {
    max_reg = std::max(max_reg, idx);
    for (char c : comps)
      if (!written[idx].count(c)) reads_before_write.insert(idx);
  }

  void NoteOp(const Result& r, const string& op) {
    static const std::regex reg(R"(^r(\d+)$)");
    std::smatch m;
    if (!std::regex_match(r.target, m, reg)) return;
    const int idx = std::stoi(m[1]);
    for (int i = 0; i < 4; ++i)
      if (r.comps[i]) last_op[{idx, "xyzw"[i]}] = op;
  }

  Result ParseResult(const string& tok) {
    static const std::regex re(R"(^(r|o|oPos|oPts|oC|oDepth|eA|eM)(\d*)(?:\.([xyzw01_]+))?$)");
    std::smatch m;
    if (!std::regex_match(tok, m, re)) Err("bad result operand " + tok);
    const string kind = m[1], idx = m[2];
    Result r{kind + idx, {'x', 'y', 'z', 'w'}};
    if (m[3].matched) {
      const string mask = m[3];
      if (mask == "_") {
        r.comps = {0, 0, 0, 0};
      } else {
        if (mask.size() != 4) Err("bad result mask " + tok);
        for (int i = 0; i < 4; ++i) r.comps[i] = mask[i] == '_' ? 0 : mask[i];
      }
    }
    if (kind == "r") {
      const int n = std::stoi(idx);
      max_reg = std::max(max_reg, n);
      for (int i = 0; i < 4; ++i)
        if (r.comps[i]) written[n].insert("xyzw"[i]);
    } else if (kind == "eA" || kind == "eM") {
      Err("memexport is not supported");
    } else {
      exports.insert(r.target);
    }
    return r;
  }

  string ParseSource(const string& tok, int count) {
    static const std::regex re(
        R"(^(-?)(r|c)(_abs)?(?:\[(\d+)\]|(\d+)|\[(\d+)\+(?:aL|a0)\]|\[aL\]|\[a0\])(?:\.([xyzw]+))?$)");
    std::smatch m;
    if (!std::regex_match(tok, m, re)) Err("bad source operand " + tok);
    const bool neg = m[1].length() != 0, is_abs = m[3].matched, is_reg = m[2] == "r";
    const char* relative = tok.find("aL") != string::npos ? "aL" : tok.find("a0") != string::npos ? "a0" : nullptr;
    const int idx = m[4].matched ? std::stoi(m[4]) : m[5].matched ? std::stoi(m[5]) : m[6].matched ? std::stoi(m[6]) : 0;
    if (relative && is_reg) Err("relative addressing of a register is not supported");
    string swz = m[7].matched ? string(m[7]) : string("xyzw");
    if (swz.size() == 1) swz = string(4, swz[0]);
    const auto head = [&](size_t n) { return swz.substr(0, std::min(n, swz.size())); };
    string base;
    if (is_reg) {
      ReadReg(idx, count == 1 || count == 2 ? head(count) : head(4));
      base = "r" + N(idx);
    } else if (relative) {
      base = F("c[{} + {}]", {N(idx), relative});
      uses_a0 = uses_a0 || string(relative) == "a0";
    } else {
      base = "c[" + N(idx) + "]";
    }
    string expr;
    if (count == 1) expr = base + "." + head(1);
    else if (count == 2) expr = base + "." + head(2);
    else expr = swz != "xyzw" ? base + "." + head(4) : base;
    if (is_abs) expr = "abs(" + expr + ")";
    if (neg) expr = "(-" + expr + ")";
    return expr;
  }

  static Strings WriteMasked(const Result& r, const string& value) {
    if (r.comps == Comps{'x', 'y', 'z', 'w'}) return {F("{} = {};", {r.target, value})};
    Strings out;
    for (int i = 0; i < 4; ++i) {
      const char ch = r.comps[i];
      if (!ch) continue;
      const string dst(1, "xyzw"[i]);
      if (ch == '0') out.push_back(F("{}.{} = 0.0;", {r.target, dst}));
      else if (ch == '1') out.push_back(F("{}.{} = 1.0;", {r.target, dst}));
      else out.push_back(F("{}.{} = {}.{};", {r.target, dst, value, string(1, ch)}));
    }
    return out;
  }
  void Emit(const Strings& lines) { body.insert(body.end(), lines.begin(), lines.end()); }

  // ----- instructions -------------------------------------------------------------------------------
  void FetchVertex(const string& op, const string& rest) {
    const Strings parts = Parts(rest);
    const bool full = op == "vfetch_full";
    string index_op;
    if (full) {
      if (parts.size() < 3) Err("bad vfetch_full", rest);
      if (parts[1] != "r0.x" || written[0].count('x')) computed_index = true;
      ParseSource(parts[1], 1);
      static const std::regex re(R"(^r(\d+)\.([xyzw])$)");
      std::smatch m;
      if (std::regex_match(parts[1], m, re)) {
        auto it = last_op.find({std::stoi(m[1]), string(m[2])[0]});
        if (it != last_op.end()) index_op = it->second;
      }
    }
    const Result r = ParseResult(parts[0]);
    NoteOp(r, op);
    size_t pos = 1;
    int slot = 0;
    if (full) {
      if (!Starts(parts[2], "vf")) Err("vfetch_full without a fetch constant", rest);
      slot = std::stoi(parts[2].substr(2));
      pos = 3;
    }
    const auto kv = KeyValues(parts, pos);
    if (full) {
      cur_slot = slot;
      stride_words = std::stoi(Get(kv, "Stride", "0"));
      if (instanced) {
        const string cls = index_op == "mad" ? "vertex" : index_op == "mul" ? "instance" : "";
        if (cls.empty()) Err("instancing fetch index: not index mod N (mad) or index / N (mul)", rest);
        // One stream may be read both ways (4AC026289ADA3D1C): the class belongs to the attribute.
        cur_instance = cls == "instance";
      }
    }
    bool constants_only = true;
    for (char c : r.comps) constants_only = constants_only && (!c || c == '0' || c == '1');
    if (constants_only) {
      Emit(WriteMasked(r, "vec4(0.0)"));
      return;
    }
    attrs.push_back({cur_slot, std::stoi(Get(kv, "Offset", "0")), 0, Get(kv, "DataFormat", "FMT_UNDEFINED"), cur_instance});
    Emit(WriteMasked(r, "in_" + N(attrs.size() - 1)));
  }

  string TexSizeExpr(int slot) {
    if (vertex) return F("vec2(textureSize(tf_{}, 0))", {N(slot)});
    tex_sizes.insert(slot);
    return F("tsize[{}].{}", {N(slot / 2), (slot & 1) ? "zw" : "xy"});
  }

  void FetchTexture(const string& op, const string& rest) {
    const Strings parts = Parts(rest);
    string dim = op == "tfetch1D" ? "1D" : op == "tfetch2D" ? "2D" : op == "tfetch3D" ? "3D" : op == "tfetchCube" ? "Cube" : "";
    if (dim.empty()) Err("unsupported fetch " + op, rest);
    if (parts.size() < 3) Err("bad tfetch", rest);
    const int ncomp = dim == "1D" ? 1 : dim == "2D" ? 2 : 3;
    string coord = ParseSource(parts[1], ncomp != 3 ? ncomp : 4);
    const Result r = ParseResult(parts[0]);
    if (!Starts(parts[2], "tf")) Err("tfetch without a fetch constant", rest);
    const int slot = std::stoi(parts[2].substr(2));
    if (ncomp == 3) coord = "(" + coord + ").xyz";
    if (dim == "Cube") {
      uses_cube = true;
      coord = "xe_cube_dir(" + coord + ")";
    }
    if (dim == "1D") {
      coord = "vec2(" + coord + ", 0.5)";
      dim = "2D";
    }
    auto [it, first] = textures.try_emplace(slot, dim);
    if (!first && it->second != dim) Err("texture slot used with two dimensions", rest);
    string lod;
    for (size_t i = 3; i < parts.size(); ++i) {
      const string& p = parts[i];
      const size_t eq = p.find('=');
      const string k = p.substr(0, eq);
      if (p == "UnnormalizedTextureCoords=true") {
        coord = F("({}) / {}", {coord, TexSizeExpr(slot)});
      } else if ((k == "OffsetX" || k == "OffsetY") && dim == "2D") {
        const string v = p.substr(eq + 1);
        const string off = k == "OffsetX" ? F("vec2({}, 0.0)", {v}) : F("vec2(0.0, {})", {v});
        const string size = TexSizeExpr(slot);
        coord = F("(({}) + {} / {})", {coord, off, size});
      } else if (p == "UseRegisterLOD=true") {
        lod = "tex_lod";
      } else if (k != "FetchValidOnly" && k != "UseComputedLOD" && k != "MagFilter" && k != "MinFilter" &&
                 k != "MipFilter" && k != "AnisoFilter") {
        Err("unsupported tfetch attribute " + p, rest);
      }
    }
    const string t = "tex_" + N(++tmp);
    if (!lod.empty()) body.push_back(F("vec4 {} = textureLod(tf_{}, {}, {});", {t, N(slot), coord, lod}));
    else if (!vertex) body.push_back(F("vec4 {} = texture(tf_{}, {});", {t, N(slot), coord}));
    else body.push_back(F("vec4 {} = textureLod(tf_{}, {}, 0.0);", {t, N(slot), coord}));
    Emit(WriteMasked(r, t));
  }

  string VectorExpr(const string& op, const Strings& a) {
    const size_t need = op == "mad" || op == "cndeq" || op == "cndge" || op == "cndgt" || op == "dp2add" ? 3
                        : op == "frc" || op == "trunc" || op == "floor" || op == "max4" ? 1 : 2;
    if (a.size() < need) Err("too few operands for " + op);
    auto f = [&](const char* fmt, std::initializer_list<string> args) { return F(fmt, args); };
    if (op == "add") return f("({} + {})", {a[0], a[1]});
    if (op == "mul") return f("({} * {})", {a[0], a[1]});
    if (op == "max") return f("max({}, {})", {a[0], a[1]});
    if (op == "min") return f("min({}, {})", {a[0], a[1]});
    if (op == "seq") return f("vec4(equal({}, {}))", {a[0], a[1]});
    if (op == "sgt") return f("vec4(greaterThan({}, {}))", {a[0], a[1]});
    if (op == "sge") return f("vec4(greaterThanEqual({}, {}))", {a[0], a[1]});
    if (op == "sne") return f("vec4(notEqual({}, {}))", {a[0], a[1]});
    if (op == "frc") return f("fract({})", {a[0]});
    if (op == "trunc") return f("trunc({})", {a[0]});
    if (op == "floor") return f("floor({})", {a[0]});
    if (op == "mad") return f("({} * {} + {})", {a[0], a[1], a[2]});
    if (op == "cndeq") return f("mix({}, {}, vec4(notEqual({}, vec4(0.0))))", {a[1], a[2], a[0]});
    if (op == "cndge") return f("mix({}, {}, vec4(lessThan({}, vec4(0.0))))", {a[1], a[2], a[0]});
    if (op == "cndgt") return f("mix({}, {}, vec4(lessThanEqual({}, vec4(0.0))))", {a[1], a[2], a[0]});
    if (op == "dp4") return f("vec4(dot({}, {}))", {a[0], a[1]});
    if (op == "dp3") return f("vec4(dot(({}).xyz, ({}).xyz))", {a[0], a[1]});
    if (op == "dp2add") return f("vec4(dot(({}).xy, ({}).xy) + ({}).x)", {a[0], a[1], a[2]});
    if (op == "max4") return f("vec4(max(max(({}).x, ({}).y), max(({}).z, ({}).w)))", {a[0], a[0], a[0], a[0]});
    if (op == "setp_eq_push" || op == "setp_ne_push" || op == "setp_gt_push" || op == "setp_ge_push") {
      const string cmp = op == "setp_eq_push" ? "== 0.0" : op == "setp_ne_push" ? "!= 0.0"
                         : op == "setp_gt_push" ? "> 0.0" : ">= 0.0";
      extra_pred = f("p0 = (({}).w == 0.0 && ({}).w {});", {a[0], a[1], cmp});
      return f("vec4((({}).x == 0.0 && ({}).x {}) ? 0.0 : ({}).x + 1.0)", {a[0], a[1], cmp, a[0]});
    }
    if (op == "kill_eq" || op == "kill_gt" || op == "kill_ge" || op == "kill_ne") {
      const string fn = op == "kill_eq" ? "equal" : op == "kill_gt" ? "greaterThan"
                        : op == "kill_ge" ? "greaterThanEqual" : "notEqual";
      extra_kill = f("if (any({}({}, {}))) discard;", {fn, a[0], a[1]});
      return f("vec4(float(any({}({}, {}))))", {fn, a[0], a[1]});
    }
    if (op == "cube") {
      uses_cube = true;
      return f("xe_cube(vec3(({}).y, ({}).x, ({}).z))", {a[1], a[1], a[1]});
    }
    if (op == "dst") return f("vec4(1.0, ({}).y * ({}).y, ({}).z, ({}).w)", {a[0], a[1], a[0], a[1]});
    Err("vector op " + op + " is not implemented");
  }

  string ScalarExpr(const string& op, const Strings& a) {
    const size_t need = op == "adds" || op == "addsc" || op == "muls" || op == "mulsc" || op == "maxs" ||
                        op == "mins" || op == "subs" || op == "subsc" || op == "maxas" ? 2
                        : op == "setp_clr" || op == "retain_prev" ? 0 : 1;
    if (a.size() < need) Err("too few operands for " + op);
    auto f = [&](const char* fmt, std::initializer_list<string> args) { return F(fmt, args); };
    if (op == "adds" || op == "addsc") return f("({} + {})", {a[0], a[1]});
    if (op == "adds_prev") return f("({} + ps)", {a[0]});
    if (op == "muls" || op == "mulsc") return f("({} * {})", {a[0], a[1]});
    if (op == "muls_prev") return f("({} * ps)", {a[0]});
    if (op == "maxs" || op == "maxas") return f("max({}, {})", {a[0], a[1]});
    if (op == "mins") return f("min({}, {})", {a[0], a[1]});
    if (op == "subs" || op == "subsc") return f("({} - {})", {a[0], a[1]});
    if (op == "subs_prev") return f("({} - ps)", {a[0]});
    if (op == "seqs") return f("float({} == 0.0)", {a[0]});
    static const std::regex minus_abs(R"(\(-abs\([^()]*\)\))"), just_abs(R"(abs\([^()]*\))");
    if (!vertex && op == "sgts" && std::regex_match(a[0], minus_abs)) return "0.0";
    if (!vertex && op == "sges" && std::regex_match(a[0], just_abs)) return "1.0";
    if (op == "sgts") return f("float({} > 0.0)", {a[0]});
    if (op == "sges") return f("float({} >= 0.0)", {a[0]});
    if (op == "snes") return f("float({} != 0.0)", {a[0]});
    if (op == "frcs") return f("fract({})", {a[0]});
    if (op == "truncs") return f("trunc({})", {a[0]});
    if (op == "floors") return f("floor({})", {a[0]});
    if (op == "exp") return f("exp2({})", {a[0]});
    if (op == "log" || op == "logc") return f("log2({})", {a[0]});
    if (op == "rcp" || op == "rcpc" || op == "rcpf") return f("(1.0 / {})", {a[0]});
    if (op == "rsq" || op == "rsqc" || op == "rsqf") return f("inversesqrt({})", {a[0]});
    if (op == "sqrt") return f("sqrt({})", {a[0]});
    if (op == "sin") return f("sin({})", {a[0]});
    if (op == "cos") return f("cos({})", {a[0]});
    if (op == "setp_eq" || op == "setp_ne" || op == "setp_gt" || op == "setp_ge") {
      const string cmp = op == "setp_eq" ? "== 0.0" : op == "setp_ne" ? "!= 0.0" : op == "setp_gt" ? "> 0.0" : ">= 0.0";
      extra_pred = f("p0 = ({} {});", {a[0], cmp});
      return "float(!p0)";
    }
    if (op == "setp_inv") {
      extra_pred = f("p0 = ({} == 1.0);", {a[0]});
      return f("(p0 ? 0.0 : (({} == 0.0) ? 1.0 : {}))", {a[0], a[0]});
    }
    if (op == "setp_pop") {
      extra_pred = f("p0 = (({} - 1.0) <= 0.0);", {a[0]});
      return f("(p0 ? 0.0 : ({} - 1.0))", {a[0]});
    }
    if (op == "setp_clr") {
      extra_pred = "p0 = false;";
      return "3.402823466e+38";
    }
    if (op == "setp_rstr") {
      extra_pred = f("p0 = ({} == 0.0);", {a[0]});
      return f("(p0 ? 0.0 : {})", {a[0]});
    }
    if (op == "kills_eq" || op == "kills_gt" || op == "kills_ge" || op == "kills_ne" || op == "kills_one") {
      const string cmp = op == "kills_eq" ? "== 0.0" : op == "kills_gt" ? "> 0.0" : op == "kills_ge" ? ">= 0.0"
                         : op == "kills_ne" ? "!= 0.0" : "== 1.0";
      extra_kill = f("if ({} {}) discard;", {a[0], cmp});
      return f("float({} {})", {a[0], cmp});
    }
    if (op == "retain_prev") return "ps";
    Err("scalar op " + op + " is not implemented");
  }

  void EmitAlu(const std::optional<AluPart>& vec, const std::optional<AluPart>& sca, std::optional<bool> pred) {
    extra_pred.clear();
    extra_kill.clear();
    std::optional<std::pair<Result, string>> vres, sres;
    if (vec) {
      Strings a;
      for (const string& o : vec->ops) a.push_back(ParseSource(o, 4));
      Result r = ParseResult(vec->res);
      NoteOp(r, vec->op);
      string expr = VectorExpr(vec->op, a);
      if (vec->sat) expr = "clamp(" + expr + ", 0.0, 1.0)";
      vres = {r, expr};
    }
    if (sca) {
      Strings a;
      if (kTwoOperandScalar.count(sca->op)) {
        if (sca->ops.size() < 2) Err("too few operands for " + sca->op);
        a.push_back(ParseSource(sca->ops[0], 1));
        a.push_back(ParseSource(sca->ops[1], 1));
      } else if (kTwoComponentScalar.count(sca->op)) {
        if (sca->ops.empty()) Err("too few operands for " + sca->op);
        const string two = ParseSource(sca->ops[0], 2);
        a = {"(" + two + ").x", "(" + two + ").y"};
      } else if (!sca->ops.empty()) {
        a = {ParseSource(sca->ops[0], 1)};
      }
      Result r = ParseResult(sca->res);
      NoteOp(r, sca->op);
      string expr = ScalarExpr(sca->op, a);
      if (sca->sat) expr = "clamp(" + expr + ", 0.0, 1.0)";
      sres = {r, expr};
    }
    const string n = N(++tmp);
    Strings stmts;
    if (vres) stmts.push_back(F("vec4 v{} = {};", {n, vres->second}));
    if (sres) stmts.push_back(F("float s{} = {};", {n, sres->second}));
    if (!extra_pred.empty()) stmts.push_back(extra_pred);
    if (sres) {
      stmts.push_back(F("ps = s{};", {n}));
      if (sca->op == "maxas") stmts.push_back(F("a0 = int(clamp(floor(s{} + 0.5), -256.0, 255.0));", {n}));
    }
    auto add = [&](const Strings& l) { stmts.insert(stmts.end(), l.begin(), l.end()); };
    if (vres) add(WriteMasked(vres->first, "v" + n));
    if (sres) add(WriteMasked(sres->first, "vec4(s" + n + ")"));
    if (!extra_kill.empty()) stmts.push_back(extra_kill);
    if (pred) {
      body.push_back(*pred ? "if (p0) {" : "if (!p0) {");
      for (const string& s : stmts) body.push_back("  " + s);
      body.push_back("}");
    } else {
      Emit(stmts);
    }
  }

  // ----- parsing ------------------------------------------------------------------------------------
  AluPart ParseAluPart(const string& s) {
    static const std::regex re(R"(^([a-z0-9_]+?)(_sat)?\s+(\S+?)(?:,\s*(.*))?$)");
    std::smatch m;
    const string t = Strip(s);
    if (!std::regex_match(t, m, re)) Err("bad ALU text " + s);
    AluPart p{m[1], m[2].matched, m[3], {}};
    if (m[4].matched && m[4].length()) p.ops = Parts(m[4]);
    return p;
  }
  static std::pair<std::optional<bool>, string> StripPred(const string& s) {
    const string t = Strip(s);
    if (Starts(t, "(p0)")) return {true, Strip(t.substr(4))};
    if (Starts(t, "(!p0)")) return {false, Strip(t.substr(5))};
    return {std::nullopt, t};
  }

  std::vector<Block> Parse() {
    std::vector<Block> blocks;
    std::optional<Block> cur;
    struct Pending {
      std::optional<AluPart> vec, sca;
      std::optional<bool> pred;
    };
    std::optional<Pending> pending;
    auto flush = [&] {
      if (pending) {
        EmitAlu(pending->vec, pending->sca, pending->pred);
        pending.reset();
      }
    };
    auto end_block = [&] {
      flush();
      if (cur) {
        cur->stmts = body;
        blocks.push_back(*cur);
      }
      body.clear();
      cur.reset();
    };
    static const std::regex cf(R"(^/\*\s*(\d+)\.(\d+)\s*\*/\s*(.*)$)"), instr(R"(^/\*\s*(\d+)\s*\*/\s*(.*)$)");
    static const std::regex jmp(R"(^c?jmp\s+(?:(!?b\d+),\s*)?L(\d+)$)"), loop(R"(^(loop|endloop)\s+i(\d+),\s*L(\d+)$)");
    for (const string& raw : Split(text, '\n')) {
      const string line = raw.substr(0, raw.find_last_not_of(" \t\r") + 1);
      if (line.empty()) continue;
      std::smatch m;
      if (std::regex_match(line, m, cf)) {
        end_block();
        const int idx = std::stoi(m[1]) * 2 + std::stoi(m[2]);
        const string rest_of = m[3];
        auto [pred, t] = StripPred(Strip(rest_of.substr(0, rest_of.find("//"))));
        const Strings words = Words(t);
        const string op = words.empty() ? "" : words[0];
        Block b;
        b.index = idx;
        b.pred = pred;
        if (op == "exec" || op == "exece" || op == "cexec" || op == "cexece") {
          const string rest = Strip(t.substr(op.size()));
          if (Starts(rest, "b") || Starts(rest, "!b")) b.cond = Strip(rest.substr(0, rest.find(',')));
          b.kind = "exec";
          b.end = op.back() == 'e';
          cur = b;
        } else if (op == "jmp" || op == "cjmp") {
          has_jump = true;
          std::smatch j;
          if (!std::regex_match(t, j, jmp)) Err("bad jump", line);
          b.kind = "jmp";
          b.cond = j[1].matched ? string(j[1]) : "";
          b.target = std::stoi(j[2]);
          blocks.push_back(b);
        } else if (op == "alloc" || op == "cnop" || op == "nop") {
          b.kind = "nop";
          blocks.push_back(b);
        } else if (op == "loop" || op == "endloop") {
          std::smatch l;
          if (!std::regex_match(t, l, loop)) Err("bad loop", line);
          has_loop = true;
          b.kind = op;
          b.loop = std::stoi(l[2]);
          b.target = std::stoi(l[3]);
          blocks.push_back(b);
        } else {
          Err("unsupported control flow", line);
        }
        continue;
      }
      string t;
      if (std::regex_match(line, m, instr)) {
        t = Strip(m[2]);
      } else {
        t = Strip(line);
        if (Starts(t, "label L")) {
          end_block();
          continue;
        }
      }
      if (t == "serialize") continue;
      if (Starts(t, "+")) {
        if (!pending) Err("scalar co-issue without a vector part", line);
        pending->sca = ParseAluPart(StripPred(t.substr(1)).second);
        continue;
      }
      flush();
      auto [pred, code] = StripPred(t);
      if (!cur) Err("instruction outside an exec block", line);
      const Strings words = Words(code);
      const string op = words.empty() ? "" : words[0];
      const size_t start = body.size();
      const bool vfetch = op == "vfetch_full" || op == "vfetch_mini", tfetch = Starts(op, "tfetch");
      const string args = Strip(code.substr(op.size()));
      if (vfetch) {
        FetchVertex(op, args);
      } else if (tfetch) {
        FetchTexture(op, args);
      } else if (op == "setTexLOD") {
        if (words.size() < 2) Err("bad setTexLOD", line);
        uses_lod = true;
        body.push_back("tex_lod = " + ParseSource(words[1], 1) + ";");
        continue;
      } else if (op == "getWeights2D") {
        const Strings parts = Parts(args);
        if (parts.size() < 3) Err("bad getWeights2D", line);
        const string coord = ParseSource(parts[1], 2);
        const Result r = ParseResult(parts[0]);
        const int slot = std::stoi(parts[2].substr(2));
        const auto kv = KeyValues(parts, 3);
        const string w = "w" + N(++tmp);
        const string size = TexSizeExpr(slot);
        body.push_back(F("vec2 {} = fract(({}) * {} - 0.5 + vec2({}, {}));",
                         {w, coord, size, Get(kv, "OffsetX", "0.0"), Get(kv, "OffsetY", "0.0")}));
        Emit(WriteMasked(r, "vec4(" + w + ", 0.0, 0.0)"));
        continue;
      }
      if (pred && body.size() > start && (vfetch || tfetch)) {
        const Strings inner(body.begin() + start, body.end());
        body.resize(start);
        body.push_back(*pred ? "if (p0) {" : "if (!p0) {");
        for (const string& l : inner) body.push_back("  " + l);
        body.push_back("}");
        continue;
      }
      if (vfetch || tfetch || op == "nop") continue;
      const string plain = op.size() > 4 && op.compare(op.size() - 4, 4, "_sat") == 0 ? op.substr(0, op.size() - 4) : op;
      if (kVectorOps.count(op) || kVectorOps.count(plain)) pending = Pending{ParseAluPart(code), std::nullopt, pred};
      else if (kScalarOps.count(op) || kScalarOps.count(plain)) pending = Pending{std::nullopt, ParseAluPart(code), pred};
      else Err("unknown instruction " + code, line);
    }
    end_block();
    return blocks;
  }

  // ----- output -------------------------------------------------------------------------------------
  std::vector<int> Interpolators() const {
    static const std::regex re(R"(^o(\d+)$)");
    std::set<int> out;
    std::smatch m;
    for (const string& e : exports)
      if (std::regex_match(e, m, re)) out.insert(std::stoi(m[1]));
    return {out.begin(), out.end()};
  }
  std::vector<int> Colors() const {
    std::set<int> out;
    for (const string& e : exports)
      if (Starts(e, "oC")) out.insert(std::stoi(e.substr(2)));
    return {out.begin(), out.end()};
  }

  string BlockCondition(const Block& b) {
    string conds;
    if (b.pred) conds = *b.pred ? "p0" : "!p0";
    if (!b.cond.empty()) {
      const bool neg = b.cond[0] == '!';
      const int n = std::stoi(b.cond.substr(b.cond.find_first_not_of("!b")));
      if (!conds.empty()) conds += " && ";
      conds += F("{}(((bools[{}][{}] >> {}u) & 1u) != 0u)", {neg ? "!" : "", N(n / 128), N((n % 128) / 32), N(n % 32)});
    }
    return conds;
  }

  string Generate(const std::vector<Block>& blocks) {
    const std::vector<int> interps = Interpolators(), colors = Colors();
    Strings out = {"#version 460", F("// tmnt xenos2glsl: {} ({})", {name, vertex ? "vert" : "frag"})};
    const string ind = "  ";
    if (vertex) {
      out.push_back("invariant gl_Position;");
      // Locations count binding by binding (one binding per fetch constant, in first-use order).
      std::vector<int> slots;
      for (const Attr& a : attrs)
        if (std::find(slots.begin(), slots.end(), a.slot) == slots.end()) slots.push_back(a.slot);
      int location = 0;
      for (int slot : slots)
        for (Attr& a : attrs)
          if (a.slot == slot) a.location = location++;
      for (size_t i = 0; i < attrs.size(); ++i)
        out.push_back(F("layout(location = {}) in vec4 in_{};  // vf{} offset {} {}",
                        {N(attrs[i].location), N(i), N(attrs[i].slot), N(attrs[i].offset), attrs[i].format}));
    } else {
      for (int k : reads_before_write) out.push_back(F("layout(location = {}) in vec4 i_{};", {N(k), N(k)}));
      for (const auto& [slot, dim] : textures)
        out.push_back(F("layout(binding = {}) uniform sampler{} tf_{};", {N(slot), dim, N(slot)}));
    }
    out.push_back("layout(std140, binding = 0) uniform Consts { vec4 c[256]; };");
    out.push_back("layout(std140, binding = 1) uniform Sys { vec4 ndc_scale; vec4 ndc_offset; vec4 alpha; uvec4 bools[2]; uvec4 loops[8]; };");
    if (!tex_sizes.empty())
      out.push_back("layout(std140, binding = 2) uniform TexSize { vec4 tsize[16]; };  // slot n: tsize[n / 2].xy (even) / .zw (odd)");
    if (vertex) {
      for (int k : interps) out.push_back(F("layout(location = {}) out vec4 o_{};", {N(k), N(k)}));
    } else {
      for (int k : colors) out.push_back(F("layout(location = {}) out vec4 oC_{};", {N(k), N(k)}));
    }
    if (uses_cube) {
      for (const char* l : {
               "vec4 xe_cube(vec3 d) {",
               "  vec3 a = abs(d); float ma, sc, tc, face;",
               "  if (a.z >= a.x && a.z >= a.y) { ma = d.z; face = d.z < 0.0 ? 5.0 : 4.0; sc = d.z < 0.0 ? -d.x : d.x; tc = -d.y; }",
               "  else if (a.y >= a.x) { ma = d.y; face = d.y < 0.0 ? 3.0 : 2.0; sc = d.x; tc = d.y < 0.0 ? -d.z : d.z; }",
               "  else { ma = d.x; face = d.x < 0.0 ? 1.0 : 0.0; sc = d.x < 0.0 ? d.z : -d.z; tc = -d.y; }",
               "  return vec4(tc, sc, 2.0 * ma, face);",
               "}",
               "vec3 xe_cube_dir(vec3 c) {",
               "  float u = 2.0 * (c.x - 1.0) - 1.0, v = 2.0 * (c.y - 1.0) - 1.0; int f = int(c.z + 0.5);",
               "  if (f == 0) return vec3(1.0, -v, -u); if (f == 1) return vec3(-1.0, -v, u);",
               "  if (f == 2) return vec3(u, 1.0, v); if (f == 3) return vec3(u, -1.0, -v);",
               "  if (f == 4) return vec3(u, -v, 1.0); return vec3(-u, -v, -1.0);",
               "}"})
        out.push_back(l);
    }
    out.push_back("void main() {");
    if (uses_a0) out.push_back(ind + "int a0 = 0;");
    if (uses_lod) out.push_back(ind + "float tex_lod = 0.0;");
    for (int i = 0; i <= max_reg; ++i) {
      if (!vertex && reads_before_write.count(i)) out.push_back(F("{}vec4 r{} = i_{};", {ind, N(i), N(i)}));
      else if (vertex && i == 0 && instanced)
        out.push_back(ind + "vec4 r0 = vec4(float(gl_VertexID) + alpha.w, 0.0, 0.0, 0.0);  // the vertex index");
      else out.push_back(F("{}vec4 r{} = vec4(0.0);", {ind, N(i)}));
    }
    for (const string& e : exports) out.push_back(F("{}vec4 {} = vec4(0.0);", {ind, e}));
    out.push_back(ind + "bool p0 = false;");
    out.push_back(ind + "float ps = 0.0;");
    auto add = [&](const string& prefix, const Strings& stmts) {
      for (const string& s : stmts) out.push_back(prefix + s);
    };
    auto body_of = [&](const string& prefix, const Block& b) {
      const string cond = BlockCondition(b);
      if (!cond.empty()) {
        out.push_back(prefix + "if (" + cond + ") {");
        add(prefix + "  ", b.stmts);
        out.push_back(prefix + "}");
      } else {
        add(prefix, b.stmts);
      }
    };
    if (has_loop) {
      out.push_back(ind + "int aL = 0;");
      if (has_jump) {
        std::set<int> counters;
        for (const Block& b : blocks)
          if (b.kind == "loop") counters.insert(b.loop);
        for (int n : counters)
          out.push_back(F("{}int li_{} = 0, lcount_{} = 0, lstep_{} = 0;", {ind, N(n), N(n), N(n)}));
      }
    }
    if (!has_jump) {
      for (const Block& b : blocks) {
        if (b.kind == "loop") {
          out.push_back(ind + F("{ uint lc = loops[{}][{}]; int lcount = int(lc & 255u); aL = int((lc >> 8) & 255u); "
                                "int lstep = int(int((lc >> 16) & 255u) << 24) >> 24;", {N(b.loop / 4), N(b.loop % 4)}));
          out.push_back(ind + "for (int li = 0; li < lcount; ++li) {");
        } else if (b.kind == "endloop") {
          out.push_back(ind + "aL += lstep; } }");
        } else if (b.kind == "exec") {
          body_of(ind, b);
        }
      }
    } else {
      bool flat = !vertex;
      for (size_t i = 0; i < blocks.size(); ++i) {
        const Block& b = blocks[i];
        if (b.kind == "jmp" && b.target <= b.index) flat = false;
        if (b.kind == "loop" || b.kind == "endloop") flat = false;
        if (i + 1 < blocks.size() && b.index >= blocks[i + 1].index) flat = false;
      }
      const string bi = ind + (flat ? "  " : "    ");
      out.push_back(ind + "int pc = 0;");
      if (!flat) {
        out.push_back(ind + "while (pc >= 0) {");
        out.push_back(ind + "  switch (pc) {");
      }
      for (size_t i = 0; i < blocks.size(); ++i) {
        const Block& b = blocks[i];
        out.push_back(ind + (flat ? F("if (pc == {}) {", {N(b.index)}) : F("  case {}: {", {N(b.index)})));
        const string nxt = N(i + 1 < blocks.size() ? blocks[i + 1].index : -1);
        if (b.kind == "exec") {
          body_of(bi, b);
          out.push_back(bi + "pc = " + (b.end ? "-1" : nxt) + ";");
        } else if (b.kind == "jmp") {
          const string cond = BlockCondition(b);
          if (!cond.empty()) out.push_back(bi + F("pc = ({}) ? {} : {};", {cond, N(b.target), nxt}));
          else out.push_back(bi + "pc = " + N(b.target) + ";");
        } else if (b.kind == "loop") {
          const string n = N(b.loop);
          out.push_back(bi + F("{ uint lc = loops[{}][{}]; lcount_{} = int(lc & 255u); aL = int((lc >> 8) & 255u); "
                               "lstep_{} = int(int((lc >> 16) & 255u) << 24) >> 24; li_{} = 0; }",
                               {N(b.loop / 4), N(b.loop % 4), n, n, n}));
          out.push_back(bi + F("pc = lcount_{} > 0 ? {} : {};", {n, nxt, N(b.target)}));
        } else if (b.kind == "endloop") {
          const string n = N(b.loop);
          out.push_back(bi + F("aL += lstep_{}; pc = ++li_{} < lcount_{} ? {} : {};", {n, n, n, N(b.target), nxt}));
        } else {
          out.push_back(bi + "pc = " + nxt + ";");
        }
        out.push_back(ind + (flat ? "}" : "  } break;"));
      }
      if (!flat) {
        out.push_back(ind + "  default: pc = -1; break;");
        out.push_back(ind + "  }");
        out.push_back(ind + "}");
      }
    }
    if (vertex) {
      out.push_back(ind + "gl_Position = vec4(oPos.xy * ndc_scale.xy + ndc_offset.xy * oPos.w, "
                          "oPos.z * ndc_scale.z + ndc_offset.z * oPos.w, oPos.w);");
      for (int k : interps) out.push_back(F("{}o_{} = o{};", {ind, N(k), N(k)}));
    } else {
      if (!colors.empty()) {
        out.push_back(ind + "// Alpha test (RB_COLORCONTROL): alpha.x enable, alpha.y function, alpha.z reference.");
        out.push_back(ind + "if (alpha.x > 0.5) {");
        out.push_back(ind + "  uint f = uint(alpha.y); float a = oC0.w; bool pass = f == 7u || (f == 1u && a < alpha.z) || "
                            "(f == 2u && a == alpha.z) || (f == 3u && a <= alpha.z) || (f == 4u && a > alpha.z) || "
                            "(f == 5u && a != alpha.z) || (f == 6u && a >= alpha.z);");
        out.push_back(ind + "  if (!pass) discard;");
        out.push_back(ind + "}");
      }
      for (int k : colors) out.push_back(F("{}oC_{} = oC{};", {ind, N(k), N(k)}));
    }
    out.push_back("}");
    string joined;
    for (const string& l : out) joined += l + "\n";
    return joined;
  }
};

string GeometryGlsl(const string& name, const std::vector<int>& interps) {
  string out = "#version 460\n// tmnt xenos2glsl: " + name + " (geom: rectangle lists)\n"
               "layout(triangles) in;\nlayout(triangle_strip, max_vertices = 4) out;\n";
  for (int k : interps)
    out += F("layout(location = {}) in vec4 g_{}[];\nlayout(location = {}) out vec4 o_{};\n", {N(k), N(k), N(k), N(k)});
  out += "void main() {\n  for (int i = 0; i < 3; i++) {\n    gl_Position = gl_in[i].gl_Position;\n";
  for (int k : interps) out += F("    o_{} = g_{}[i];\n", {N(k), N(k)});
  out += "    EmitVertex();\n  }\n"
         "  gl_Position = gl_in[1].gl_Position + gl_in[2].gl_Position - gl_in[0].gl_Position;\n";
  for (int k : interps) out += F("  o_{} = g_{}[1] + g_{}[2] - g_{}[0];\n", {N(k), N(k), N(k), N(k)});
  return out + "  EmitVertex();\n  EndPrimitive();\n}\n";
}

XenosGlsl Translate(const string& text, bool vertex, const string& name, bool instanced, bool& computed_index) {
  Translator t{text, vertex, name, instanced};
  const std::vector<Block> blocks = t.Parse();
  XenosGlsl out;
  out.glsl = t.Generate(blocks);
  computed_index = t.computed_index;
  if (vertex) out.geom = GeometryGlsl(name, t.Interpolators());
  for (int s : t.tex_sizes) out.tsize += (out.tsize.empty() ? "" : " ") + N(s);
  if (!out.tsize.empty()) out.tsize += "\n";
  if (instanced) {
    static const std::regex re(R"(\(r0\.xxxx \+ c\[(\d+)\]\.([xyzw])\2\2\2\))");
    std::set<std::pair<int, string>> bias;
    for (std::sregex_iterator it(out.glsl.begin(), out.glsl.end(), re), end; it != end; ++it)
      bias.insert({std::stoi((*it)[1]), (*it)[2]});
    std::string slots;
    std::set<int> instance;
    for (const Attr& a : t.attrs)
      if (a.instance) instance.insert(a.slot);
    for (int s : instance) slots += (slots.empty() ? "" : " ") + N(95 - s);
    if (out.glsl.find("trunc(c[19].x") == string::npos || bias.size() != 1 || instance.empty())
      throw std::runtime_error("instancing shader without the c19.x divisor, one index bias or an instance stream");
    // 96 + location: an attribute of a per-instance stream that is read per vertex after all.
    std::set<int> per_vertex;
    for (const Attr& a : t.attrs)
      if (!a.instance && instance.count(a.slot)) per_vertex.insert(a.location);
    for (int l : per_vertex) slots += " " + N(96 + l);
    out.inst = F("{} {} {}\n", {N(bias.begin()->first), N(string("xyzw").find(bias.begin()->second)), slots});
  }
  return out;
}

}  // namespace

XenosGlsl TranslateXenos(const std::string& disassembly, bool vertex, const std::string& name) {
  // The SDK was built without exceptions in places, this file must not let one out.
  try {
    bool computed_index = false;
    XenosGlsl out = Translate(disassembly, vertex, name, false, computed_index);
    if (computed_index) out = Translate(disassembly, vertex, name, true, computed_index);
    return out;
  } catch (const std::exception& e) {
    XenosGlsl out;
    out.error = e.what();
    return out;
  }
}

}  // namespace tmnt
