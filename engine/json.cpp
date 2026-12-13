// Patch <-> JSON. A tiny parser for exactly what to_json writes (objects, arrays, numbers, booleans, strings).
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <locale>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include "resynth.h"

namespace resynth {

namespace {

// numbers always with a '.' (snprintf/strtod follow the host's locale, which may use ',')
std::string num(double v) {
  if (!std::isfinite(v)) v = 0;
  std::ostringstream o;
  o.imbue(std::locale::classic());
  o << std::setprecision(9) << v;
  return o.str();
}

struct Value {
  enum Kind { Null, Num, Bool, Str, Arr, Obj } kind = Null;
  double n = 0;
  bool b = false;
  std::string s;
  std::vector<Value> arr;
  std::map<std::string, Value> obj;
  const Value* get(const std::string& k) const {
    auto it = obj.find(k);
    return kind == Obj && it != obj.end() ? &it->second : nullptr;
  }
};

class Parser {
 public:
  explicit Parser(const std::string& s) : s_(s) {}
  Value parse() {
    Value v = value(0);
    ws();
    if (i_ != s_.size()) fail("trailing characters");
    return v;
  }

 private:
  const std::string& s_;
  size_t i_ = 0;
  [[noreturn]] void fail(const char* what) { throw std::runtime_error(std::string("patch JSON: ") + what); }
  void ws() { while (i_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[i_]))) ++i_; }
  bool eat(char c) { ws(); if (i_ < s_.size() && s_[i_] == c) { ++i_; return true; } return false; }
  Value value(int depth) {
    if (depth > 16) fail("nested too deep");
    ws();
    if (i_ >= s_.size()) fail("unexpected end");
    Value v;
    const char c = s_[i_];
    if (c == '{') {
      ++i_; v.kind = Value::Obj;
      if (eat('}')) return v;
      do {
        ws();
        Value key = str();
        if (!eat(':')) fail("expected ':'");
        v.obj[key.s] = value(depth + 1);
      } while (eat(','));
      if (!eat('}')) fail("expected '}'");
    } else if (c == '[') {
      ++i_; v.kind = Value::Arr;
      if (eat(']')) return v;
      do {
        v.arr.push_back(value(depth + 1));
        if (v.arr.size() > 4096) fail("array too long");
      } while (eat(','));
      if (!eat(']')) fail("expected ']'");
    } else if (c == '"') {
      v = str();
    } else if (s_.compare(i_, 4, "true") == 0) {
      i_ += 4; v.kind = Value::Bool; v.b = true;
    } else if (s_.compare(i_, 5, "false") == 0) {
      i_ += 5; v.kind = Value::Bool;
    } else if (s_.compare(i_, 4, "null") == 0) {
      i_ += 4;
    } else {
      size_t j = i_;
      while (j < s_.size() && j - i_ < 40 && (std::isdigit(static_cast<unsigned char>(s_[j])) || s_[j] == '-' || s_[j] == '+' ||
                                              s_[j] == '.' || s_[j] == 'e' || s_[j] == 'E')) ++j;
      std::istringstream in(s_.substr(i_, j - i_));
      in.imbue(std::locale::classic());
      if (j == i_ || !(in >> v.n) || !in.eof()) fail("bad value");
      i_ = j; v.kind = Value::Num;
    }
    return v;
  }
  Value str() {
    if (i_ >= s_.size() || s_[i_] != '"') fail("expected string");
    ++i_;
    Value v; v.kind = Value::Str;
    while (i_ < s_.size() && s_[i_] != '"') {
      if (s_[i_] == '\\' && i_ + 1 < s_.size()) ++i_;  // simple escapes only (names are ASCII)
      v.s += s_[i_++];
      if (v.s.size() > 256) fail("string too long");
    }
    if (i_ >= s_.size()) fail("unterminated string");
    ++i_;
    return v;
  }
};

double clampd(double v, double lo, double hi) { return std::isfinite(v) ? std::min(hi, std::max(lo, v)) : lo; }

}  // namespace

std::string to_json(const Patch& p) {
  std::ostringstream o;
  o << "{\n  \"format\": 1,\n";
  auto kv = [&](const char* k, double v) { o << "  \"" << k << "\": " << num(v) << ",\n"; };
  kv("root_note", p.root_note); kv("key_track", p.key_track);
  kv("pitch_st", p.pitch_st); kv("pitch_ms", p.pitch_ms); kv("pitch2_st", p.pitch2_st); kv("pitch2_ms", p.pitch2_ms);
  kv("tone_db", p.tone_db); kv("brightness", p.brightness); kv("tone_decay", p.tone_decay);
  kv("tone_attack", p.tone_attack); kv("stretch", p.stretch); kv("drive", p.drive);
  kv("noise_db", p.noise_db); kv("noise_tone", p.noise_tone); kv("noise_decay", p.noise_decay);
  kv("noise_attack", p.noise_attack); kv("bursts", p.bursts); kv("burst_ms", p.burst_ms);
  kv("cutoff_hz", p.cutoff_hz); kv("resonance", p.resonance); kv("filter_env_oct", p.filter_env_oct);
  kv("filter_env_ms", p.filter_env_ms); kv("attack_ms", p.attack_ms); kv("release_ms", p.release_ms); kv("length_ms", p.length_ms);
  o << "  \"one_shot\": " << (p.one_shot ? "true" : "false") << ",\n";
  kv("velocity", p.velocity); kv("volume_db", p.volume_db); kv("sample_seconds", p.sample_seconds);
  o << "  \"partials\": [";
  for (size_t i = 0; i < p.partials.size(); ++i) {
    const auto& q = p.partials[i];
    o << (i ? ",\n    " : "\n    ") << "[" << num(q.ratio) << ", " << num(q.level) << ", " << num(q.attack_ms) << ", "
      << num(q.decay_s) << "]";
  }
  o << "\n  ],\n  \"bands\": [";
  for (int k = 0; k < kBands; ++k) {
    const auto& b = p.bands[size_t(k)];
    o << (k ? ",\n    " : "\n    ") << "[" << num(b.level) << ", " << num(b.attack_ms) << ", " << num(b.decay_s) << "]";
  }
  o << "\n  ]\n}\n";
  return o.str();
}

Patch from_json(const std::string& json) {
  if (json.size() > 1 << 20) throw std::runtime_error("patch JSON: too large");
  const Value v = Parser(json).parse();
  if (v.kind != Value::Obj) throw std::runtime_error("patch JSON: not an object");
  Patch p;
  auto rd = [&](const char* k, double& out, double lo, double hi) {
    if (const Value* x = v.get(k); x && x->kind == Value::Num) out = clampd(x->n, lo, hi);
  };
  rd("root_note", p.root_note, 0, 127); rd("key_track", p.key_track, 0, 1);
  rd("pitch_st", p.pitch_st, -48, 48); rd("pitch_ms", p.pitch_ms, 0.5, 2000);
  rd("pitch2_st", p.pitch2_st, -48, 48); rd("pitch2_ms", p.pitch2_ms, 0.2, 2000);
  rd("tone_db", p.tone_db, -60, 24); rd("brightness", p.brightness, -24, 24); rd("tone_decay", p.tone_decay, 0.05, 20);
  rd("tone_attack", p.tone_attack, 0.05, 20); rd("stretch", p.stretch, -0.2, 0.2); rd("drive", p.drive, 0, 1);
  rd("noise_db", p.noise_db, -60, 24); rd("noise_tone", p.noise_tone, -24, 24); rd("noise_decay", p.noise_decay, 0.05, 20);
  rd("noise_attack", p.noise_attack, 0.05, 20);
  double bursts = p.bursts; rd("bursts", bursts, 1, 8); p.bursts = int(std::lround(bursts));
  rd("burst_ms", p.burst_ms, 1, 100);
  rd("cutoff_hz", p.cutoff_hz, 20, 20000); rd("resonance", p.resonance, 0, 1); rd("filter_env_oct", p.filter_env_oct, -8, 8);
  rd("filter_env_ms", p.filter_env_ms, 1, 5000); rd("attack_ms", p.attack_ms, 0, 5000); rd("release_ms", p.release_ms, 1, 10000);
  rd("length_ms", p.length_ms, 0, 60000);
  if (const Value* x = v.get("one_shot"); x && x->kind == Value::Bool) p.one_shot = x->b;
  rd("velocity", p.velocity, 0, 1); rd("volume_db", p.volume_db, -60, 24); rd("sample_seconds", p.sample_seconds, 0, 3600);
  auto at = [](const Value& a, size_t i) { return i < a.arr.size() && a.arr[i].kind == Value::Num ? a.arr[i].n : 0.0; };
  if (const Value* a = v.get("partials"); a && a->kind == Value::Arr) {
    for (const auto& e : a->arr) {
      if (e.kind != Value::Arr || p.partials.size() >= size_t(kMaxPartials)) continue;
      Partial q;
      q.ratio = clampd(at(e, 0), 0.01, 200); q.level = clampd(at(e, 1), 0, 16);
      q.attack_ms = clampd(at(e, 2), 0, 5000); q.decay_s = clampd(at(e, 3), 0.001, 60);
      p.partials.push_back(q);
    }
  }
  if (const Value* a = v.get("bands"); a && a->kind == Value::Arr) {
    for (size_t k = 0; k < a->arr.size() && k < size_t(kBands); ++k) {
      const Value& e = a->arr[k];
      if (e.kind != Value::Arr) continue;
      Band& b = p.bands[k];
      b.level = clampd(at(e, 0), 0, 16); b.attack_ms = clampd(at(e, 1), 0, 5000); b.decay_s = clampd(at(e, 2), 0.001, 60);
    }
  }
  return p;
}

}  // namespace resynth
