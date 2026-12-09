#!/usr/bin/env python3
"""
make_release.py - monta release/payload a partir do build (depois de tools/build_all.ps1).

  python release/make_release.py VERSAO

Copia main.exe (compilado), PSXCDABS.C/H, o XML e o mkpsxiso do projeto para release/payload
e grava manifest.json com os hashes dos arquivos do CD original (para conferir o CD do jogador).
Nenhum arquivo do jogo vai para o payload.
"""
import hashlib
import json
import os
import re
import shutil
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
GAME = os.path.join(ROOT, "PSXDOOM", "GAME")
CFG = json.load(open(os.path.join(HERE, "game.json"), encoding="utf-8"))
TOOLS = ["mkpsxiso.exe", "libgcc_s_dw2-1.dll", "libstdc++-6.dll", "licensea.dat", CFG["xml"]]


def sha(path):
    return hashlib.sha256(open(path, "rb").read()).hexdigest()


def main():
    version = sys.argv[1] if len(sys.argv) > 1 else "dev"
    xml = open(os.path.join(GAME, CFG["xml"]), encoding="latin-1").read()
    image = re.search(r'image_name\s*=\s*"([^"]+)"', xml).group(1)
    cue = re.search(r'cue_sheet\s*=\s*"([^"]+)"', xml).group(1)
    exe_src = re.search(r'source\s*=\s*"(MAIN\.EXE)"', xml, re.I).group(1)

    pd = os.path.join(HERE, "payload")
    shutil.rmtree(pd, ignore_errors=True)
    os.makedirs(pd)
    for t in TOOLS:
        shutil.copyfile(os.path.join(GAME, t), os.path.join(pd, t))
    shutil.copyfile(os.path.join(GAME, "main.exe"), os.path.join(pd, exe_src))

    cd = os.path.join(GAME, "CD")
    files = {}
    for dp, _, fns in os.walk(cd):
        for fn in fns:
            rel = os.path.relpath(os.path.join(dp, fn), cd).replace(os.sep, "/")
            if rel == CFG["replaced"] or fn == "tmp.txt":
                continue
            p = os.path.join(dp, fn)
            loose = rel.upper().endswith(".STR") or "/CDAUDIO/" in rel.upper()   # so o tamanho importa
            files[rel] = {"size": os.path.getsize(p), "sha256": None if loose else sha(p)}
    manifest = {
        "title": CFG["title"], "version": version, "disc": CFG["disc"],
        "boot": CFG["boot"], "boot_sha256": sha(os.path.join(cd, CFG["boot"])),
        "out_folder": CFG["out_folder"],
        "mkpsxiso_args": ["-y", "-makeabs", "-lba2", "doom.txt", "-lba", "doom_.txt", CFG["xml"]],
        "abs_sha256": {"PSXCDABS.C": sha(os.path.join(GAME, "PSXCDABS.C")),
                       "PSXCDABS.H": sha(os.path.join(GAME, "PSXCDABS.H"))},
        "image_files": [image, cue],
        "files": files,
    }
    json.dump(manifest, open(os.path.join(pd, "manifest.json"), "w", encoding="utf-8"), indent=1)
    print("payload: %d arquivos do CD no manifest, exe %d bytes" % (len(files), os.path.getsize(os.path.join(pd, exe_src))))
    for n in sorted(os.listdir(pd)):
        print("  ", n)


if __name__ == "__main__":
    main()
