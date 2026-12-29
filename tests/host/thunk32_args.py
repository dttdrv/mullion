#!/usr/bin/env python3
"""contract: a 32-bit program's shader compilation arguments reach airconv whole. winemetal's unix side rebuilds each
argument struct of airconv_public.h from its 32-bit mirror field by field (sm50_compilation_argument32_convert), so a
field added to the struct and not to the converter is whatever the allocation held, or 0 since it callocs: #419 added
forced_samples and a 32-bit forced draw got heap garbage as a loop count. Every field of every struct the converter
builds is held to an assignment `data-><field>` in its case; a union counts by any of its members, an array by a
memcpy into it. Check both an omitted scalar and a partial pixel state copy."""
import pathlib
import re
import sys

STRUCT = re.compile(r"^struct (SM50_SHADER_\w+_DATA) \{\n(.*?)^\};", re.M | re.S)
CASE = re.compile(r"SM50_ARGUMENT32\(\s*(SM50_SHADER_\w+_DATA),")
# only D3D12 passes it, and D3D12 is not built for x86 (src/meson.build): its case keeps the bytecode alone
D3D12_ONLY = {"SM50_SHADER_MESH_SHADER_DATA"}


def fields(body):
  """the struct's members, each a list of names that store it (a union's members are one field)"""
  body = re.sub(r"/\*.*?\*/|//[^\n]*", "", body, flags=re.S)
  out, union = [], None
  for line in body.splitlines():
    line = line.strip()
    if line.startswith("union"):
      union = []
    elif line.startswith("}") and union is not None:
      out.append(union)
      union = None
    elif line.endswith(";"):
      name = re.findall(r"(\w+)\s*(?:\[[^\]]*\])?\s*;$", line)[0]
      if name == "next":
        continue
      if union is not None:
        union.append(name)
      else:
        out.append([name])
  return out


def check(header, converter):
  structs = {name: fields(body) for name, body in STRUCT.findall(header)}
  at = converter.find("sm50_compilation_argument32_convert(")
  end = converter.find("thunk32_SM50Compile(", at)
  if at < 0 or end < 0:
    return ["no sm50_compilation_argument32_convert in the converter, so nothing was measured"], 0
  text = converter[at:end]
  cases = [(m.group(1), m.start()) for m in CASE.finditer(text)]
  reasons, counted = [], 0
  for i, (name, start) in enumerate(cases):
    case = text[start:cases[i + 1][1] if i + 1 < len(cases) else len(text)]
    if name in D3D12_ONLY:
      continue
    if name not in structs:
      reasons.append(f"{name}: built by the converter, and not in airconv_public.h")
      continue
    for names in structs[name]:
      counted += 1
      if not any(re.search(rf"data->{n}\s*=|memcpy\(data->{n}\b", case) for n in names):
        reasons.append(f"{name}.{names[0]}: never assigned from the 32-bit argument")
  return reasons, counted


def main():
  root = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[2]
  header = (root / "src/airconv/airconv_public.h").read_text()
  converter = (root / "src/winemetal/unix/airconv_bridge.c").read_text()
  reasons, counted = check(header, converter)
  # a partial copy of the pixel state loses forced_samples, just as skipping a scalar loses it
  faults = [
      ("SM50_SHADER_COMMON_DATA.flags", "data->flags = src->flags;", ""),
      ("SM50_SHADER_PSO_PIXEL_SHADER_DATA.state", "data->state = src->state;",
       "data->state.sample_mask = src->state.sample_mask;"),
  ]
  for field, copy, partial in faults:
    dropped = converter.replace(copy, partial, 1)
    if dropped == converter or not any(field in r for r in check(header, dropped)[0]):
      reasons.append(f"a converter without {field} was not reported")
  print(f"thunk32 args: {counted} fields of {len(set(CASE.findall(converter)))} argument structs")
  for reason in reasons:
    print(f"wrong: {reason}")
  print(f"{'failed' if reasons else 'passed'}: {len(reasons) or counted + len(faults)} {'wrong results' if reasons else 'checks'}")
  return 1 if reasons else 0


if __name__ == "__main__":
  sys.exit(main())
