#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""dtbo2h.py in.dtbo out.h name: turn a compiled overlay into a C array."""
import sys

src, dst, name = sys.argv[1:4]
data = open(src, "rb").read()
with open(dst, "w") as f:
    f.write("static const unsigned char %s[] __aligned(8) = {%s};\n" % (name, ",".join(map(str, data))))
    f.write("static const unsigned int %s_len = %d;\n" % (name, len(data)))
