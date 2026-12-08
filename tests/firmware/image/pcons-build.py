from pathlib import Path

from pcons import PathToken

from popcorn_build.config import project_dir
from popcorn_build.firmware import add_firmware

here = Path(__file__).resolve().parent
prefix_map = PathToken(
    prefix="-ffile-prefix-map=", path=project_dir, path_type="absolute", suffix="=."
)
sources = [here / "main.c", here / "shapes.c"]

add_firmware("image", "image", sources)

_, image_dw4 = add_firmware("image", "image-dw4", sources)
if image_dw4 is not None:
    image_dw4.private.compile_flags.extend(["-gdwarf-4", "-Wa,--gdwarf-4"])

_, image_dw5 = add_firmware("image", "image-dw5", sources)
if image_dw5 is not None:
    image_dw5.private.compile_flags.extend(["-gdwarf-5", "-Wa,--gdwarf-5"])

_, image_dw5gcc = add_firmware("image", "image-dw5gcc", sources)
if image_dw5gcc is not None:
    image_dw5gcc.private.compile_flags.extend(["-gdwarf-5", "-gno-as-loc-support"])

types_sources = [here / "types.c", here / "main_types.c"]
_, image_types = add_firmware("image", "image-types", types_sources)
if image_types is not None:
    image_types.private.compile_flags.extend(["-gdwarf-5", "-Wa,--gdwarf-5"])

lto_sources = [here / "lto_main.c", here / "lto_peer.c", here / "lto_memcpy.c"]
_, image_lto = add_firmware("image", "image-lto", lto_sources)
if image_lto is not None:
    image_lto.private.compile_flags.append("-flto")
    image_lto.private.link_flags.extend(["-flto", "-Os", "-g", prefix_map])

cxx_flags = [
    "-std=c++23",
    "-Os",
    "-g",
    "-fno-exceptions",
    "-fno-rtti",
    "-Wall",
    "-Wextra",
    "-Werror",
    prefix_map,
]
cxx_sources = [here / "cxx_methods.cpp"]
_, image_cxx = add_firmware("image", "image-cxx", cxx_sources)
if image_cxx is not None:
    image_cxx.private.compile_flags.extend(cxx_flags)
_, image_cxx_lto = add_firmware("image", "image-cxx-lto", cxx_sources)
if image_cxx_lto is not None:
    image_cxx_lto.private.compile_flags.extend([*cxx_flags, "-flto"])
    image_cxx_lto.private.link_flags.extend(["-flto", "-Os", "-g", prefix_map])

cxx_names_base = [
    "-std=c++23",
    "-fno-exceptions",
    "-fno-rtti",
    "-fno-threadsafe-statics",
    "-Wall",
    "-Wextra",
    "-Werror",
    prefix_map,
]
cxx_names_sources = [here / "cxx_names.cpp", here / "cxx_names_b.cpp"]
_, cxx_names_debug = add_firmware("image", "cxx-names-debug", cxx_names_sources)
if cxx_names_debug is not None:
    cxx_names_debug.private.compile_flags.extend([*cxx_names_base, "-Og", "-g3", "-flto=auto"])
    cxx_names_debug.private.link_flags.extend(["-flto=auto", "-Og", "-g3", prefix_map])
_, cxx_names_nolto = add_firmware("image", "cxx-names-nolto", cxx_names_sources)
if cxx_names_nolto is not None:
    cxx_names_nolto.private.compile_flags.extend([*cxx_names_base, "-Og", "-g3"])
    cxx_names_nolto.private.link_flags.append(prefix_map)
_, cxx_names_release = add_firmware("image", "cxx-names-release", cxx_names_sources)
if cxx_names_release is not None:
    cxx_names_release.private.compile_flags.extend([*cxx_names_base, "-Oz", "-flto=auto"])
    cxx_names_release.private.link_flags.extend(["-flto=auto", "-Oz", prefix_map])
_, cxx_names_oz = add_firmware("image", "cxx-names-oz", cxx_names_sources)
if cxx_names_oz is not None:
    cxx_names_oz.private.compile_flags.extend([*cxx_names_base, "-Oz", "-g3", "-flto=auto"])
    cxx_names_oz.private.link_flags.extend(["-flto=auto", "-Oz", "-g3", prefix_map])
add_firmware("image", "cxx-names-one", [here / "cxx_names_one.c"])
