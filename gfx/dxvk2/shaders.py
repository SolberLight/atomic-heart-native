"""Compile DXVK 2.7.1's built-in GLSL shaders (the meson lists, see prepare.py: shaders.txt) to
embedded SPIR-V headers, as meson's glsl_generator does (Vulkan 1.3, --vn <name>).
   shaders.py <prepared dxvk dir>"""
import pathlib, subprocess, sys
root = pathlib.Path(sys.argv[1]).resolve()
out = root / "generated"
out.mkdir(exist_ok=True)
n = 0
for rel in (root / "shaders.txt").read_text().split():
    sh = root / rel
    subprocess.run(["glslangValidator", "--quiet", "--target-env", "vulkan1.3", "--vn", sh.stem,
                    str(sh), "-o", str(out / (sh.stem + ".h"))], check=True)
    n += 1
print(f"{n} built-in shaders generated for Vulkan 1.3")
