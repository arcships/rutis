"""Read a Cordis patch as data. Expressions are never executed here."""
from pathlib import Path
import re
import json
from urllib.parse import quote
from .packages import Error

def read(file:Path):
    try:
        import yaml
    except ImportError as exc:
        raise Error("import-cordis needs PyYAML 6.0.3 in the developer environment") from exc

    class Loader(yaml.SafeLoader):
        # Cordis uses the YAML 1.2 core schema. Keep words like yes, on and no as strings.
        yaml_implicit_resolvers={
            key:[(tag,rule) for tag,rule in values
                 if tag not in ("tag:yaml.org,2002:bool","tag:yaml.org,2002:timestamp",
                                "tag:yaml.org,2002:int","tag:yaml.org,2002:float")]
            for key,values in yaml.SafeLoader.yaml_implicit_resolvers.items()
        }
        def compose_node(self,parent,index):
            if self.check_event(yaml.AliasEvent):
                raise Error(f"{file}: aliases are not supported")
            return super().compose_node(parent,index)

        def construct_mapping(self,node,deep=False):
            result={}
            for k,v in node.value:
                key=self.construct_object(k,deep=True)
                if not isinstance(key,str) or key in result:
                    raise Error(f"{file}:{k.start_mark.line+1}: expected unique string keys")
                result[key]=self.construct_object(v,deep=True)
            return result

    Loader.add_implicit_resolver("tag:yaml.org,2002:bool",
        re.compile(r"^(?:true|True|TRUE|false|False|FALSE)$"),list("tTfF"))
    Loader.add_implicit_resolver("tag:yaml.org,2002:int",
        re.compile(r"^(?:[-+]?[0-9]+|0o[0-7]+|0x[0-9a-fA-F]+)$"),list("+-0123456789"))
    Loader.add_implicit_resolver("tag:yaml.org,2002:float",
        re.compile(r"^[-+]?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][-+]?[0-9]+)?$"),list("+-0123456789."))
    def integer(loader,node):
        value=loader.construct_scalar(node)
        return int(value,0 if value.startswith(("0o","0x")) else 10)
    Loader.add_constructor("tag:yaml.org,2002:int",integer)
    Loader.add_constructor("tag:yaml.org,2002:js",
        lambda loader,node: {"__jsExpr":loader.construct_scalar(node)})
    if file.stat().st_size>16*1024*1024: raise Error(f"{file}: patch exceeds 16 MiB")
    try:
        patches=yaml.load(file.read_text(encoding="utf-8-sig"),Loader=Loader)
        json.dumps(patches,allow_nan=False)
    except (yaml.YAMLError,TypeError,RecursionError,ValueError) as exc:
        raise Error(f"{file}: unsupported patch data") from exc
    if not isinstance(patches,list) or not all(isinstance(p,dict) for p in patches):
        raise Error(f"{file}: expected patch array")

    base=file.absolute().parent.as_uri().rstrip("/")
    def resolve(rows):
        if not isinstance(rows,list): raise Error(f"{file}: expected inserted row array")
        for row in rows:
            if not isinstance(row,dict): raise Error(f"{file}: expected row object")
            name=row.get("name")
            if isinstance(name,str) and name.startswith(("./","../")):
                row["name"]=base+"/"+quote(name.removeprefix("./"),safe="/:~")
            if row.get("group") and isinstance(row.get("config"),list):
                resolve(row["config"])
    for patch in patches:
        if "insert" in patch: resolve(patch["insert"])
    return patches
