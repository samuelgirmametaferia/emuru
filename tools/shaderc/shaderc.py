#!/usr/bin/env python3
"""GLSL to the TGSI text Rayleigh takes (user/shaders -> user/shaders/shaders.h).

Mesa already contains the translator: its VirGL driver turns any GL program
into TGSI to send to a host, and prints it when asked. This runs each program
through that driver against a local virgl_test_server. The result is checked
in, so building Emuru needs none of this.

    tools/shaderc/shaderc.py          needs Mesa, EGL headers, virglrenderer
"""
import os
import re
import subprocess
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
SHADERS = os.path.join(HERE, "..", "..", "user", "shaders")
PROGRAMS = ["surface", "path", "reuse", "filter", "show"]


def flatten(name):
    text = open(os.path.join(SHADERS, name)).read()
    return re.sub(r'#include "(.+?)"', lambda m: flatten(m.group(1)), text)


def tidy(lines):
    # Comments and indentation are for people; the host parses 60 000 bytes at most.
    return "\n".join(re.sub(r"\s+", " ", line).strip() for line in lines) + "\n"


def main():
    with tempfile.TemporaryDirectory() as work:
        tool, sock = os.path.join(work, "compile"), os.path.join(work, "sock")
        subprocess.run(["cc", "-O1", "-o", tool, os.path.join(HERE, "compile.c"), "-lEGL", "-lGL"], check=True)
        server = subprocess.Popen(["virgl_test_server", "--use-egl-surfaceless", "--multi-clients", "--socket-path", sock],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            for _ in range(50):
                if os.path.exists(sock):
                    break
                time.sleep(0.1)
            vertex, out = None, ["/* Made by tools/shaderc/shaderc.py from the .frag files here. */"]
            for name in PROGRAMS:
                source = os.path.join(work, name + ".frag")
                open(source, "w").write("#version 410 core\n" + flatten(name + ".frag"))
                run = subprocess.run([tool, os.path.join(SHADERS, "screen.vert"), source], capture_output=True, text=True,
                                     env={**os.environ, "VTEST_SOCKET_NAME": sock, "LIBGL_ALWAYS_SOFTWARE": "1",
                                          "GALLIUM_DRIVER": "virpipe", "VIRGL_DEBUG": "tgsi,verbose"})
                if run.returncode:
                    raise SystemExit(f"{name}:\n{run.stderr[-4000:]}")
                lines = [l.replace("MESA: info: ", "", 1) for l in (run.stderr + run.stdout).splitlines()]
                stages = {}
                for i, line in enumerate(lines):
                    if line in ("VERT", "FRAG"):
                        end = next(k for k in range(i, len(lines)) if lines[k].endswith(": END"))
                        stages[line] = tidy(lines[i:end + 1])
                # Only the components written matter: ".xy, IN[0].xyyy" and ".xy, IN[0].xyxx" are one shader.
                def written(text):
                    return re.sub(r"(\w+ \w+\[\d+\]\.(\w+), )(.*)", lambda m: m[1] + re.sub(
                        r"\.(\w{4})", lambda s: "." + s[1][:len(m[2])], m[3]), text)
                if vertex is not None and written(vertex) != written(stages["VERT"]):
                    raise SystemExit(f"{name} needs another vertex shader:\n{vertex}\n{stages['VERT']}")
                vertex = stages["VERT"]
                samplers = re.findall(r"uniform (\w+) size=1 type=0x8b5e", run.stderr)
                print(f"{name:10} {len(stages['FRAG']):6} bytes  textures: {' '.join(samplers) or '-'}")
                assert len(stages["FRAG"]) < 60000
                out.append(f"static const char shader_{name}[] =\n" +
                           "\n".join(f'    "{l}\\n"' for l in stages["FRAG"].splitlines()) + ";")
            out.insert(1, "static const char shader_screen[] =\n" +
                       "\n".join(f'    "{l}\\n"' for l in vertex.splitlines()) + ";")
            open(os.path.join(SHADERS, "shaders.h"), "w").write("\n".join(out) + "\n")
        finally:
            server.terminate()


if __name__ == "__main__":
    main()
