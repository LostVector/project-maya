"""Export selected DeepSeek MXFP4 experts and their map for Maya's TCP decode worker."""

import argparse
import hashlib
from pathlib import Path
import re

EXPERT = re.compile(r"layers\.(\d+)\.ffn\.experts\.(\d+)\.w([123])\.weight")
DIM = 5120
FF = 2304
LAYERS = 40
EXPERTS = 384
ROLES = (1, 3, 2)  # gate, up, down


def read_selection(path):
    selected = []
    for number, line in enumerate(path.read_text().splitlines(), 1):
        fields = line.partition("#")[0].split()
        if not fields:
            continue
        try:
            layer, expert = map(int, fields)
            if not 0 <= layer < LAYERS or not 0 <= expert < EXPERTS:
                raise ValueError
        except ValueError:
            raise ValueError(f"{path}:{number}: expected a layer (0–39) and expert (0–383)") from None
        selected.append((layer, expert))
    if not selected or len(set(selected)) != len(selected):
        raise ValueError("provide a nonempty selection with unique experts")
    return selected


def selected_tensors(pack, selected):
    config = dict(line.split(maxsplit=1) for line in (pack / "ds4.txt").read_text().splitlines() if line.strip())
    if (int(config["hidden_size"]), int(config["moe_intermediate_size"])) != (DIM, FF):
        raise ValueError("the model's expert shape is unsupported")
    model = Path(config["model_dir"])
    if not model.is_absolute():
        model = pack / model
    requested = set(selected)
    files = {}
    tensors = {}
    for line in (pack / "tensors.txt").read_text().splitlines():
        fields = line.split()
        if fields and fields[0] == "file":
            _, shard, relative = line.split(maxsplit=2)
            files[int(shard)] = model / relative
        elif len(fields) > 1 and (match := EXPERT.fullmatch(fields[1])):
            layer, expert, role = map(int, match.groups())
            if (layer, expert) not in requested:
                continue
            _, _, kind, shard, offset, length, rows, cols = fields
            offset, length, rows, cols = map(int, (offset, length, rows, cols))
            expected = (DIM, FF) if role == 2 else (FF, DIM)
            if kind != "MXFP4" or (rows, cols) != expected or offset < 0 or length != DIM * FF // 32 * 17:
                raise ValueError(f"{fields[1]} has an unsupported tensor format")
            key = (layer, expert, role)
            if key in tensors:
                raise ValueError(f"duplicate tensor {fields[1]}")
            tensors[key] = (int(shard), offset, length)
    for layer, expert in selected:
        for role in ROLES:
            key = (layer, expert, role)
            if key not in tensors or tensors[key][0] not in files:
                raise ValueError(f"missing tensor or shard for expert {layer} {expert}, role {role}")
    return files, tensors


def export(pack, selection, output):
    selected = read_selection(selection)
    files, tensors = selected_tensors(pack, selected)
    output.mkdir()
    weights = output / "experts.bin"
    manifest = output / "experts.map"
    digest = hashlib.sha256()
    try:
        with weights.open("xb") as out:
            for layer, expert in selected:
                for role in ROLES:
                    shard, offset, length = tensors[layer, expert, role]
                    with files[shard].open("rb") as source:
                        source.seek(offset)
                        payload = source.read(length)
                    if len(payload) != length:
                        raise ValueError(f"short read in {files[shard]} at {offset}")
                    out.write(payload)
                    digest.update(payload)
        with manifest.open("x") as out:
            out.write(digest.hexdigest() + "\n")
            for slot, (layer, expert) in enumerate(selected):
                out.write(f"{layer} {expert} {slot}\n")
    except Exception:
        for path in (weights, manifest):
            path.unlink(missing_ok=True)
        output.rmdir()
        raise
    print(f"Exported {len(selected)} experts ({weights.stat().st_size} bytes) to {output}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pack", type=Path, help="Maya's DeepSeek Q4_K_XL pack directory")
    parser.add_argument("selection", type=Path, help="Ordered text list of layer/expert pairs")
    parser.add_argument("output", type=Path, help="New directory for experts.bin and experts.map")
    args = parser.parse_args()
    try:
        export(args.pack, args.selection, args.output)
    except (OSError, KeyError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
