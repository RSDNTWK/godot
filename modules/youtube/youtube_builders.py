import hashlib
import json
from pathlib import Path

import methods


def make_scripts(target, source, env):
    assets = json.loads(Path(str(source[2])).read_bytes())["ejs"]["assets"]
    with methods.generated_wrapper(str(target[0])) as output:
        for name, path in zip(["youtube_ejs_lib", "youtube_ejs_core"], source):
            asset = Path(str(path))
            data = asset.read_bytes().replace(b"\r\n", b"\n")
            expected = assets[asset.name]
            if len(data) != expected["bytes"] or hashlib.sha3_512(data).hexdigest() != expected["sha3_512"]:
                raise ValueError(f"Unexpected YouTube EJS asset: {asset.name}")
            output.write("static const char " + name + "[] =\n" + methods.to_raw_cstring(data.decode("utf-8")) + ";\n")
