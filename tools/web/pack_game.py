"""A project's files for its page: pack_game.py <project> <page's folder>

Writes game.pack, which the page fetches whole and puts in its memory as /Game (a little-endian u32: the length of the JSON
after it, [[path, bytes], ...], then the files one after another), and beside it, under Game/, what it reads piece by piece
while it runs: the scenes' texture pages (.fvt), cut into parts of 8 MB (Main.fvt.000, ...; engine/render/page_file.cpp):
hosts refuse files of hundreds of megabytes, or don't cache them.
"""
import json
import pathlib
import sys

# What a scene is cooked from (the cooked scene has it), what only the editor has, and the sources.
SOURCES = {".gltf", ".glb", ".bin", ".fbx", ".obj", ".blend", ".png", ".jpg", ".jpeg", ".tga", ".exr", ".hdr", ".psd", ".lock", ".cs"}
PART = 8 << 20
SKIPPED = {"Build", "Exports", "Scripts", "Cache", "Tools", ".git", ".vs", "Libraries"}


def main():
    project, page = (pathlib.Path(a).resolve() for a in sys.argv[1:3])
    scene = json.loads((project / "project.falcon").read_text("utf-8")).get("startupScene", "")
    if not (project / scene).is_file():
        sys.exit(f"{project.name} is not cooked yet ({scene} is missing): open it in the editor once")
    files = []
    for path in sorted(project.rglob("*")):
        rel = path.relative_to(project)
        if not path.is_file() or rel.parts[0] in SKIPPED or path.suffix.lower() in SOURCES or rel.name.startswith("."):
            continue
        if path.suffix.lower() == ".fvt":
            place(path, page / "Game" / rel)
        else:
            files.append((rel.as_posix(), path.read_bytes()))
    # (where the engine looks for a game's scripts: they are linked into the page's program)
    files.append(("Cache/Scripts/aot/Game.so", b""))
    index = json.dumps([[name, len(data)] for name, data in files]).encode()
    with open(page / "game.pack", "wb") as f:
        f.write(len(index).to_bytes(4, "little") + index)
        for _, data in files:
            f.write(data)
    print(f"game.pack: {len(files)} files, {sum(len(d) for _, d in files) / 1048576:.1f} MB")


def place(source, target):
    target.parent.mkdir(parents=True, exist_ok=True)
    for old in [target, *target.parent.glob(target.name + ".*")]:
        old.unlink(missing_ok=True)
    with open(source, "rb") as f:
        for i, part in enumerate(iter(lambda: f.read(PART), b"")):
            target.with_name(f"{target.name}.{i:03}").write_bytes(part)


main()
