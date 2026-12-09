#!/usr/bin/env python3
"""
Patcher de netplay para PSX Doom / Final Doom (forks PSXDOOM-RE e PSXFINALDOOM-RE de play134).

Extrai os arquivos do SEU CD (bin/cue no padrao Redump, uma faixa por arquivo), troca o
executavel do jogo pelo da versao netplay e remonta o CD com o mkpsxiso do projeto.
O CD original nao e alterado. Este pacote nao contem arquivos do jogo.

  PSXDOOM-NET-patcher.exe "Doom (USA).cue"          (ou arraste o .cue para cima do .exe)
  python patcher.py "Doom (USA).cue" --out PASTA

Precisa de Windows (o mkpsxiso incluido e um .exe) e de ~2 GB livres ao lado da saida.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

RAW = 2352


def payload_dir():
    base = getattr(sys, "_MEIPASS", os.path.dirname(os.path.abspath(__file__)))
    return os.path.join(base, "payload")


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


# ---------------- leitura do CD ----------------
def parse_cue(path):
    """Aceita Redump (um .bin por faixa) e .bin unico com todas as faixas.
    Para cada faixa calcula: arquivo, setor do INDEX 01 no arquivo, fim no arquivo e LBA no disco."""
    base = os.path.dirname(os.path.abspath(path))
    tracks, cur = [], None
    for line in open(path, encoding="latin-1"):
        line = line.strip()
        m = re.match(r'FILE\s+"(.+)"\s+BINARY', line, re.I)
        if m:
            cur = os.path.join(base, m.group(1))
            if not os.path.isfile(cur):
                raise SystemExit("Arquivo do .cue nao encontrado: " + cur)
            continue
        m = re.match(r"TRACK\s+(\d+)\s+(\S+)", line, re.I)
        if m:
            tracks.append(dict(num=int(m.group(1)), mode=m.group(2).upper(), file=cur, index={}, pregap=0))
            continue
        m = re.match(r"(INDEX\s+(\d+)|PREGAP)\s+(\d+):(\d+):(\d+)", line, re.I)
        if m and tracks:
            v = (int(m.group(3)) * 60 + int(m.group(4))) * 75 + int(m.group(5))
            if m.group(2) is None:
                tracks[-1]["pregap"] = v
            else:
                tracks[-1]["index"][int(m.group(2))] = v
    if not tracks:
        raise SystemExit("Nenhuma faixa no .cue")
    disc = 0        # LBA no disco do inicio do arquivo atual
    gaps = 0        # PREGAPs (nao gravados no arquivo) acumulados
    prev_file = None
    for i, t in enumerate(tracks):
        if t["file"] != prev_file:
            if prev_file is not None:
                disc += os.path.getsize(prev_file) // RAW
            prev_file = t["file"]
        gaps += t["pregap"]
        t["idx1"] = t["index"].get(1, 0)
        t["first"] = t["index"].get(0, t["idx1"])
        t["disc_idx1"] = disc + gaps + t["idx1"]
        t["disc_first"] = t["disc_idx1"] - (t["idx1"] - t["first"]) - t["pregap"]
        nxt = tracks[i + 1] if i + 1 < len(tracks) else None
        if nxt and nxt["file"] == t["file"]:
            t["end"] = None     # preenchido abaixo
        else:
            t["end"] = os.path.getsize(t["file"]) // RAW
    for i, t in enumerate(tracks):
        if t["end"] is None:
            n = tracks[i + 1]
            t["end"] = n["index"].get(0, n["index"].get(1, 0))
    return tracks


class Disc:
    def __init__(self, tracks):
        self.f = open(tracks[0]["file"], "rb")

    def raw(self, lba):
        self.f.seek(lba * RAW)
        return self.f.read(RAW)

    def form1(self, lba):
        return self.raw(lba)[24:24 + 2048]


def walk(disc, lba, size, path, out):
    data = b"".join(disc.form1(lba + i) for i in range((size + 2047) // 2048))
    pos = 0
    while pos < len(data):
        ln = data[pos]
        if ln == 0:
            pos = (pos // 2048 + 1) * 2048
            continue
        rec = data[pos:pos + ln]
        ext, sz, flags, nlen = struct.unpack_from("<I", rec, 2)[0], struct.unpack_from("<I", rec, 10)[0], rec[25], rec[32]
        name = rec[33:33 + nlen]
        pos += ln
        if name in (b"\x00", b"\x01"):
            continue
        name = name.decode("ascii").split(";")[0]
        su = rec[33 + nlen + (1 - nlen % 2):]
        xa = struct.unpack_from(">H", su, 4)[0] if len(su) >= 14 and su[6:8] == b"XA" else 0
        full = path + "/" + name if path else name
        if flags & 2:
            walk(disc, ext, sz, full, out)
        else:
            out.append(dict(path=full, lba=ext, size=sz, xa=xa))


def extract(tracks, dest):
    disc = Disc(tracks)
    pvd = disc.form1(16)
    if pvd[1:6] != b"CD001":
        raise SystemExit("A primeira faixa nao e uma imagem MODE2/2352 de PS1")
    root = pvd[156:190]
    files = []
    walk(disc, struct.unpack_from("<I", root, 2)[0], struct.unpack_from("<I", root, 10)[0], "", files)
    audio = [t for t in tracks if t["mode"] == "AUDIO"]
    for fi in files:
        out = os.path.join(dest, *fi["path"].split("/"))
        os.makedirs(os.path.dirname(out), exist_ok=True)
        lba = fi["lba"]
        trk = None
        for t in audio:
            if t["disc_first"] <= lba:
                trk = t
        if fi["xa"] & 0x4000 or trk:
            if not trk:
                raise SystemExit("Faixa de audio de %s nao encontrada no .cue" % fi["path"])
            with open(trk["file"], "rb") as src, open(out, "wb") as dst:
                src.seek(trk["idx1"] * RAW)
                left = (trk["end"] - trk["idx1"]) * RAW
                while left > 0:
                    b = src.read(min(left, 1 << 20))
                    if not b:
                        break
                    dst.write(b)
                    left -= len(b)
        elif fi["xa"] & 0x1000:
            with open(out, "wb") as dst:
                for i in range((fi["size"] + 2047) // 2048):
                    dst.write(disc.raw(lba + i)[16:16 + 2336])
        else:
            with open(out, "wb") as dst:
                left, i = fi["size"], 0
                while left > 0:
                    chunk = disc.form1(lba + i)[:min(2048, left)]
                    dst.write(chunk)
                    left -= len(chunk)
                    i += 1
    return files


def check_files(cd_dir, manifest):
    bad = []
    for rel, info in manifest["files"].items():
        p = os.path.join(cd_dir, *rel.split("/"))
        if not os.path.isfile(p):
            bad.append("faltando: " + rel)
        elif os.path.getsize(p) != info["size"]:
            bad.append("tamanho diferente: %s (%d, esperado %d)" % (rel, os.path.getsize(p), info["size"]))
        elif info.get("sha256") and sha256_file(p) != info["sha256"]:
            bad.append("conteudo diferente: " + rel)
    return bad


def main():
    pd = payload_dir()
    manifest = json.load(open(os.path.join(pd, "manifest.json"), encoding="utf-8"))
    ap = argparse.ArgumentParser(description="%s patcher %s" % (manifest["title"], manifest["version"]))
    ap.add_argument("cue", nargs="?", help="o .cue do seu CD original")
    ap.add_argument("--out", help="pasta de saida (padrao: ao lado do .cue)")
    ap.add_argument("--keep-temp", action="store_true", help="nao apagar a pasta temporaria")
    a = ap.parse_args()
    interactive = a.cue is None

    print("%s patcher %s" % (manifest["title"], manifest["version"]))
    print("Requer: %s\n" % manifest["disc"])
    cue = a.cue or input("Caminho do .cue do CD original: ").strip().strip('"')
    tracks = parse_cue(cue)

    out_dir = a.out or os.path.join(os.path.dirname(os.path.abspath(cue)), manifest["out_folder"])
    if os.path.abspath(out_dir) == os.path.dirname(os.path.abspath(cue)):
        raise SystemExit("A pasta de saida precisa ser diferente da pasta do CD original")
    os.makedirs(out_dir, exist_ok=True)
    work = tempfile.mkdtemp(prefix="psxnet_", dir=out_dir)
    try:
        print("Extraindo os arquivos do CD...")
        extract(tracks, os.path.join(work, "CD"))
        boot = os.path.join(work, "CD", manifest["boot"])
        if not os.path.isfile(boot) or sha256_file(boot) != manifest["boot_sha256"]:
            raise SystemExit("Este nao e o CD esperado (%s). Confira a versao e a regiao." % manifest["disc"])
        bad = check_files(os.path.join(work, "CD"), manifest)
        if bad:
            raise SystemExit("Arquivos do CD nao conferem com a versao esperada:\n  " + "\n  ".join(bad[:10]))
        print("CD reconhecido: %s OK" % manifest["disc"])

        for name in os.listdir(pd):
            if name != "manifest.json":
                shutil.copyfile(os.path.join(pd, name), os.path.join(work, name))
        print("Montando o CD com o mkpsxiso...")
        r = subprocess.run([os.path.join(work, "mkpsxiso.exe")] + manifest["mkpsxiso_args"],
                           cwd=work, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
        log = r.stdout.decode("latin-1", "replace")
        if r.returncode != 0 or "generated successfully" not in log:
            print(log[-1500:])
            raise SystemExit("O mkpsxiso falhou")
        for name, want in manifest["abs_sha256"].items():
            if sha256_file(os.path.join(work, name)) != want:
                raise SystemExit("As posicoes dos arquivos no CD (%s) nao batem com as do executavel. "
                                 "O CD de origem e diferente do esperado." % name)
        print("Tabela de LBAs confere com o executavel.")
        for name in manifest["image_files"]:
            dst = os.path.join(out_dir, name)
            if os.path.exists(dst):
                os.remove(dst)
            shutil.move(os.path.join(work, name), dst)
    finally:
        if not a.keep_temp:
            shutil.rmtree(work, ignore_errors=True)

    print("\nPronto! CD com netplay: %s" % os.path.join(out_dir, manifest["image_files"][-1]))
    if interactive:
        input("\nEnter para sair...")


if __name__ == "__main__":
    try:
        main()
    except SystemExit as e:
        if e.code not in (None, 0):
            print("\nERRO:", e.code)
            if len(sys.argv) < 2:
                input("\nEnter para sair...")
            sys.exit(1)
        raise
