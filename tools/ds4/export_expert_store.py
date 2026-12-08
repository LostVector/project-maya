"""Export every DeepSeek MXFP4 routed expert as an expert server cache store.

The store holds all 40 x 384 experts in (layer, expert) order, each in the expert server's resident format (gate, up,
down MXFP4 slices; the same bytes export_tcp_experts.py writes). The index's first line names the format; each later
line is "<layer> <expert> <sha256>". The expert server verifies an expert's digest whenever it loads it into a slot.

Write the store to a file, or to standard output with --stdout to stream it to the expert server without a local copy:

    python tools/ds4/export_expert_store.py PACK --index experts.store.index --stdout | \\
        ssh evo 'cat > /path/experts.store'
"""

import argparse
import hashlib
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from export_tcp_experts import EXPERTS, LAYERS, ROLES, selected_tensors  # noqa: E402

FORMAT = "maya-ds4-expert-store 1"


def export(pack, index_path, out):
    selected = [(layer, expert) for layer in range(LAYERS) for expert in range(EXPERTS)]
    files, tensors = selected_tensors(pack, selected)
    expert_bytes = sum(tensors[0, 0, role][2] for role in ROLES)
    handles = {}
    lines = [f"{FORMAT} {LAYERS} {EXPERTS} {expert_bytes}"]
    try:
        for layer, expert in selected:
            digest = hashlib.sha256()
            for role in ROLES:
                shard, offset, length = tensors[layer, expert, role]
                source = handles.get(shard) or handles.setdefault(shard, files[shard].open("rb"))
                source.seek(offset)
                payload = source.read(length)
                if len(payload) != length:
                    raise ValueError(f"short read in {files[shard]} at {offset}")
                out.write(payload)
                digest.update(payload)
            lines.append(f"{layer} {expert} {digest.hexdigest()}")
            if expert == EXPERTS - 1:
                print(f"layer {layer} exported", file=sys.stderr, flush=True)
    finally:
        for handle in handles.values():
            handle.close()
    out.flush()
    temporary = index_path.with_name(index_path.name + ".tmp")
    temporary.write_text("\n".join(lines) + "\n")
    temporary.replace(index_path)
    print(f"Exported {len(selected)} experts ({len(selected) * expert_bytes} bytes); index {index_path}", file=sys.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("pack", type=Path, help="Maya's DeepSeek Q4_K_XL pack directory")
    parser.add_argument("--index", type=Path, required=True, help="Where to write the store index")
    target = parser.add_mutually_exclusive_group(required=True)
    target.add_argument("--output", type=Path, help="Where to write the store")
    target.add_argument("--stdout", action="store_true", help="Write the store to standard output")
    args = parser.parse_args()
    try:
        if args.stdout:
            export(args.pack, args.index, sys.stdout.buffer)
        else:
            with args.output.open("xb") as out:
                export(args.pack, args.index, out)
    except (OSError, KeyError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
