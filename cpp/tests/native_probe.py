"""Create a standalone native project for relocated distribution checks."""
import json
from pathlib import Path
import shutil


def project(folder):
    example = Path(__file__).resolve().parents[1]/"examples/modules/counter"
    shutil.copytree(example,folder/"counter")
    config = folder/"rutis.json"
    config.write_text(json.dumps({"format":1,"runtimes":{"cpp":{}},
        "rows":[{"id":"counter","name":"cpp:counter","config":{"increment":1}}]}))
    return config
