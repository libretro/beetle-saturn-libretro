#!/usr/bin/env python3
"""air_native.py: the Metal renderer's shaders as this machine's code, for
the stand-in of tools/rhi/host_metal.c.

   air_native.py <rhi/shaders/air.h> <out dir>

Takes each macOS library of the header apart as Metal would (the container,
the hash of the bitcode in it), has llvm-dis read the AIR, and writes

   <name>.ll      the AIR as it is, with what it calls of Metal defined and
                  a way in for the stand-in: sim_<name>
   air_native.c   what each function takes, from the AIR's own metadata,
                  and the library it came in

clang then compiles both. Anything in the AIR this does not know fails
here, so the stand-in never guesses. The container's layout is as
beetle-psx-libretro's tools/mtlhost/air_native.py reads it. Needs llvm-dis
(LLVM_DIS) of an LLVM with opaque pointers, 15 or later.
"""

import hashlib
import os
import re
import struct
import subprocess
import sys


def fail(why):
    sys.exit("air_native.py: " + why)


def tags(data):
    """A run of the container's tags: name, 16-bit length, data"""
    at, out = 0, {}
    while data[at:at + 4] != b"ENDT":
        name = data[at:at + 4]
        size = struct.unpack_from("<H", data, at + 4)[0]
        out[name] = data[at + 6:at + 6 + size]
        at += 6 + size
        if at >= len(data):
            fail("a tag list with no end")
    return out


def take_apart(lib, path):
    """(name, stage, bitcode) of the one function"""
    if lib[:4] != b"MTLB":
        fail(path + ": not a Metal library")
    size, entries, _, _, _, _, _, code, code_size = struct.unpack_from("<9Q", lib, 16)
    if size != len(lib) or code + code_size != size:
        fail(path + ": the library's sizes do not add up")
    if struct.unpack_from("<I", lib, entries)[0] != 1:
        fail(path + ": more than one function")
    length  = struct.unpack_from("<I", lib, entries + 4)[0]
    entry   = tags(lib[entries + 8:entries + 4 + length])
    offsets = struct.unpack("<3Q", entry[b"OFFT"])
    length  = struct.unpack("<Q", entry[b"MDSZ"])[0]
    bitcode = lib[code + offsets[2]:code + offsets[2] + length]
    if code + offsets[2] + length > size:
        fail(path + ": the bitcode runs past the library")
    if hashlib.sha256(bitcode).digest() != entry[b"HASH"]:
        fail(path + ": the bitcode is not what its hash says")
    return entry[b"NAME"].rstrip(b"\0").decode(), entry[b"TYPE"][0], bitcode


# What the shaders call of Metal, in LLVM's words. A texture is read by the
# stand-in (sim_read: the texture, x, y, slice, four 32-bit words out).
METAL = {
    "air.convert.f.f32.s.i32": """
define internal float @air.convert.f.f32.s.i32(i32 %v) {
  %r = sitofp i32 %v to float
  ret float %r
}""",
    "air.convert.f.f32.u.i32": """
define internal float @air.convert.f.f32.u.i32(i32 %v) {
  %r = uitofp i32 %v to float
  ret float %r
}""",
    "air.convert.s.v2i32.f.v2f32": """
define internal <2 x i32> @air.convert.s.v2i32.f.v2f32(<2 x float> %v) {
  %r = call <2 x i32> @llvm.fptosi.sat.v2i32.v2f32(<2 x float> %v)
  ret <2 x i32> %r
}
declare <2 x i32> @llvm.fptosi.sat.v2i32.v2f32(<2 x float>)""",
    "air.min.u.i32": """
define internal i32 @air.min.u.i32(i32 %a, i32 %b) {
  %r = call i32 @llvm.umin.i32(i32 %a, i32 %b)
  ret i32 %r
}
declare i32 @llvm.umin.i32(i32, i32)""",
    "air.clamp.s.i32": """
define internal i32 @air.clamp.s.i32(i32 %v, i32 %low, i32 %high) {
  %a = call i32 @llvm.smax.i32(i32 %v, i32 %low)
  %r = call i32 @llvm.smin.i32(i32 %a, i32 %high)
  ret i32 %r
}
declare i32 @llvm.smax.i32(i32, i32)
declare i32 @llvm.smin.i32(i32, i32)""",
    "air.read_texture_2d.u.v4i32": """
define internal <4 x i32> @air.read_texture_2d.u.v4i32(ptr %texture, <2 x i32> %at, i32 %level, i32 %unused) {
  %out = alloca <4 x i32>, align 16
  %x = extractelement <2 x i32> %at, i32 0
  %y = extractelement <2 x i32> %at, i32 1
  call void @sim_read(ptr %texture, i32 %x, i32 %y, i32 -1, i32 %level, i32 1, ptr %out)
  %r = load <4 x i32>, ptr %out, align 16
  ret <4 x i32> %r
}""",
    "air.read_texture_2d_array.u.v4i32": """
define internal <4 x i32> @air.read_texture_2d_array.u.v4i32(ptr %texture, <2 x i32> %at, i32 %slice, i32 %level, i32 %unused) {
  %out = alloca <4 x i32>, align 16
  %x = extractelement <2 x i32> %at, i32 0
  %y = extractelement <2 x i32> %at, i32 1
  call void @sim_read(ptr %texture, i32 %x, i32 %y, i32 %slice, i32 %level, i32 1, ptr %out)
  %r = load <4 x i32>, ptr %out, align 16
  ret <4 x i32> %r
}""",
    "air.read_texture_2d.v4f32": """
define internal <4 x float> @air.read_texture_2d.v4f32(ptr %texture, <2 x i32> %at, i32 %level, i32 %unused) {
  %out = alloca <4 x float>, align 16
  %x = extractelement <2 x i32> %at, i32 0
  %y = extractelement <2 x i32> %at, i32 1
  call void @sim_read(ptr %texture, i32 %x, i32 %y, i32 -1, i32 %level, i32 0, ptr %out)
  %r = load <4 x float>, ptr %out, align 16
  ret <4 x float> %r
}""",
}

# (the stand-in's numbers: host_metal.c)
ARG_BUFFER, ARG_TEXTURE, ARG_SAMPLER, ARG_POSITION, ARG_VERTEX_ID = 1, 2, 3, 4, 5
SHAPES = {"texture2d": 0, "texture2d_array": 1}


def native(name, stage, bitcode, out):
    """Writes <name>.ll; returns what the function takes: (kind, index, shape, is unsigned, size)"""
    text = subprocess.run([os.environ.get("LLVM_DIS", "llvm-dis"), "-o", "-"], input=bitcode,
                          stdout=subprocess.PIPE, check=True).stdout.decode()
    if "air64-apple-macosx" not in text:
        fail(name + ": AIR for another system")
    text = re.sub(r"^target (datalayout|triple) = .*\n", "", text, flags=re.M)
    text = re.sub(r" addrspace\(\d+\)", "", text)
    called = set()
    for declared in re.findall(r"^declare [^@]*@([\w.]+)\(.*\n", text, re.M):
        if declared not in METAL:
            fail("%s calls %s, which the stand-in does not have" % (name, declared))
        called.add(declared)
    text = re.sub(r"^declare [^@]*@air\.[\w.]+\(.*\n", "", text, flags=re.M)
    text = re.sub(r"@main0\b", "@air_%s" % name, text)

    entry = re.search(r"^!air\.(vertex|fragment) = !\{!(\d+)\}", text, re.M)
    if not entry or (entry.group(1) == "vertex") != (stage == 0):
        fail(name + ": not the stage the library says")
    nodes = dict(re.findall(r"^!(\d+) = !\{(.*)\}$", text, re.M))
    function = [part.strip() for part in nodes[entry.group(2)].split(",")]
    taken = [part.strip().lstrip("!") for part in nodes[function[2].lstrip("!")].split(",")] if function[2] != "!{}" else []
    args, call, load = [], [], []
    for at, node in enumerate(taken):
        words = nodes[node]
        if int(words.split(",")[0].split()[-1]) != at:
            fail(name + ": arguments out of order")
        where = re.search(r'!"air\.location_index", i32 (\d+)', words)
        if '!"air.buffer"' in words:
            size = int(re.search(r'!"air\.buffer_size", i32 (\d+)', words).group(1))
            args.append((ARG_BUFFER, int(where.group(1)), 0, 0, size))
        elif '!"air.texture"' in words:
            kind = re.search(r'!"air\.arg_type_name", !"(\w+)<(\w+)', words)
            if kind.group(1) not in SHAPES:
                fail("%s takes a %s, which the stand-in does not have" % (name, kind.group(1)))
            args.append((ARG_TEXTURE, int(where.group(1)), SHAPES[kind.group(1)], int(kind.group(2) == "uint"), 0))
        elif '!"air.sampler"' in words:
            args.append((ARG_SAMPLER, int(where.group(1)), 0, 0, 0))
        elif '!"air.position"' in words:
            args.append((ARG_POSITION, 0, 0, 0, 0))
            call.append("<4 x float> %position")
            continue
        elif '!"air.vertex_id"' in words:
            args.append((ARG_VERTEX_ID, 0, 0, 0, 0))
            call.append("i32 %vertex")
            continue
        else:
            fail("%s takes what the stand-in does not know: %s" % (name, words))
        # (what is bound: the stand-in lays it out in the order of these)
        load.append("  %%s%d = getelementptr ptr, ptr %%bound, i32 %d\n  %%a%d = load ptr, ptr %%s%d, align 8"
                    % (at, len(args) - 1, at, at))
        call.append("ptr %%a%d" % at)

    if stage == 0:
        way_in = """
define void @sim_%s(ptr %%bound, i32 %%vertex, ptr %%out) {
%s
  %%r = call <{ <4 x float> }> @air_%s(%s)
  %%p = extractvalue <{ <4 x float> }> %%r, 0
  store <4 x float> %%p, ptr %%out, align 4
  ret void
}""" % (name, "\n".join(load), name, ", ".join(call))
        if not re.search(r"^define <\{ <4 x float> \}> @air_%s\(" % name, text, re.M):
            fail(name + ": a vertex function that gives more than a position")
    else:
        way_in = """
define void @sim_%s(ptr %%bound, float %%x, float %%y, ptr %%out) {
  %%p0 = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %%x, i32 0
  %%position = insertelement <4 x float> %%p0, float %%y, i32 1
%s
  %%r = call <4 x float> @air_%s(%s)
  store <4 x float> %%r, ptr %%out, align 4
  ret void
}""" % (name, "\n".join(load), name, ", ".join(call))
        if not re.search(r"^define <4 x float> @air_%s\(" % name, text, re.M):
            fail(name + ": a fragment function that gives more than a colour")

    text += "\ndeclare void @sim_read(ptr, i32, i32, i32, i32, i32, ptr)\n"
    text += "\n".join(METAL[which] for which in sorted(called)) + "\n" + way_in + "\n"
    with open(os.path.join(out, name + ".ll"), "w") as f:
        f.write(text)
    return args


def main():
    if len(sys.argv) != 3:
        fail("usage: air_native.py <rhi/shaders/air.h> <out dir>")
    out = sys.argv[2]
    with open(sys.argv[1]) as f:
        header = f.read()
    table = ["/* made by tools/rhi/metal/air_native.py from rhi/shaders/air.h */", "#include <stdint.h>",
             '#include "shaders/air.h"', '#include "host_metal.h"', ""]
    rows  = []
    for name, words in re.findall(r"^static const uint32_t rhi_air_macos_(\w+)\[\d+\] =\n\{(.*?)\n\};", header, re.M | re.S):
        words = [int(word, 16) for word in re.findall(r"0x[0-9a-f]{8}", words)]
        lib   = struct.pack("<%dI" % len(words), *words)
        lib   = lib[:struct.unpack_from("<Q", lib, 16)[0]]
        function, stage, bitcode = take_apart(lib, name)
        if function != "main0" or stage > 1:
            fail(name + ": not a vertex or fragment function called main0")
        args = native(name, stage, bitcode, out)
        table += ["void sim_%s(void);" % name,
                  "static const sim_arg_t %s_args[] = {\n%s\n};" % (
                      name, ",\n".join("   { %d, %d, %d, %d, %d }" % arg for arg in args) or "   { 0, 0, 0, 0, 0 }"), ""]
        rows.append("   { rhi_air_macos_%s, %du, %d, sim_%s, %s_args, %d }" % (name, len(lib), stage, name, name, len(args)))
    if not rows:
        fail("no library in " + sys.argv[1])
    table += ["const sim_function_t sim_functions[] = {", ",\n".join(rows), "};",
              "const unsigned sim_num_functions = %d;" % len(rows), ""]
    with open(os.path.join(out, "air_native.c"), "w") as f:
        f.write("\n".join(table))


main()
