"""Build script for pyubus (native libubus extension).

Needs libubus and libubox headers/libraries. For non-standard locations set
CFLAGS/LDFLAGS (the OpenWrt build does this) or UBUS_PREFIX=/path/to/prefix.
"""

import os

from setuptools import Extension, setup

include_dirs, library_dirs = [], []
prefix = os.environ.get("UBUS_PREFIX")
if prefix:
    include_dirs.append(os.path.join(prefix, "include"))
    library_dirs.append(os.path.join(prefix, "lib"))

setup(
    ext_modules=[
        Extension(
            "pyubus._ubus",
            sources=["pyubus/_ubus.c"],
            libraries=["ubus", "ubox"],
            include_dirs=include_dirs,
            library_dirs=library_dirs,
            extra_compile_args=["-std=gnu11", "-Wall", "-Wno-unused-parameter"],
        )
    ],
)
