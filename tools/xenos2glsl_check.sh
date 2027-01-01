#!/bin/sh
# src/gpu/xenos2glsl.cpp (the console's translator) against tools/xenos2glsl.py: same text for every dump.
#   sh tools/xenos2glsl_check.sh <dump dir>...
set -e
here=$(cd "$(dirname "$0")/.." && pwd)
tmp=$(mktemp -d)
cat > "$tmp/main.cpp" <<'EOF'
#include <fstream>
#include <iostream>
#include <sstream>
#include "xenos2glsl.h"
int main(int, char** argv) {
  std::ifstream in(argv[1]);
  std::stringstream text;
  text << in.rdbuf();
  const std::string path = argv[1], out = argv[2];
  std::string name = path.substr(path.find_last_of('/') + 1);
  name.erase(name.find(".ucode"), 6);
  const bool vertex = name.substr(name.size() - 5) == ".vert";
  const auto r = tmnt::TranslateXenos(text.str(), vertex, name);
  if (!r.error.empty()) { std::cout << "FAIL " << name << ": " << r.error << "\n"; return 1; }
  std::ofstream(out + "/" + name + ".glsl") << r.glsl;
  if (vertex) std::ofstream(out + "/" + name.substr(0, name.size() - 5) + ".geom.glsl") << r.geom;
  if (!r.inst.empty()) std::ofstream(out + "/" + name + ".inst") << r.inst;
  if (!r.tsize.empty()) std::ofstream(out + "/" + name + ".tsize") << r.tsize;
}
EOF
c++ -std=c++20 -O1 -I"$here/src/gpu" "$tmp/main.cpp" "$here/src/gpu/xenos2glsl.cpp" -o "$tmp/x2g"
mkdir "$tmp/in" "$tmp/py" "$tmp/cpp"
for d in "$@"; do cp "$d"/*.ucode.vert "$d"/*.ucode.frag "$tmp/in/" 2>/dev/null || true; done
# The Python side without the two speed-ups that the console's translator does not have.
sed -e 's/out = cube_shortcut(out)$/pass/' -e 's/out = shadow_filter(out)$/pass/' "$here/tools/xenos2glsl.py" > "$tmp/x2g.py"
python3 "$tmp/x2g.py" --all "$tmp/in" --out-dir "$tmp/py" | tail -1
fail=0
for f in "$tmp"/in/*; do "$tmp/x2g" "$f" "$tmp/cpp" || fail=1; done
n=0 bad=0
for f in "$tmp"/cpp/*; do
    n=$((n + 1))
    cmp -s "$f" "$tmp/py/$(basename "$f")" || { bad=$((bad + 1)); echo "differs: $(basename "$f")"; }
done
# and nothing that only Python wrote (its variant, JSON and bool files are not part of this)
for f in "$tmp"/py/*.vert.glsl "$tmp"/py/*.frag.glsl "$tmp"/py/*.geom.glsl "$tmp"/py/*.inst "$tmp"/py/*.tsize; do
    [ ! -f "$f" ] || [ -f "$tmp/cpp/$(basename "$f")" ] || { bad=$((bad + 1)); echo "missing: $(basename "$f")"; }
done
echo "$n files compared, $bad differ"
rm -rf "$tmp"
[ $bad = 0 ] && [ $fail = 0 ]
