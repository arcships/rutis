"""Compare actual C++ composition with Rust's frozen JavaScript oracle."""
import json
from pathlib import Path
import sys
import tempfile
from configuration import FIXTURES,ROOT,invoke

def compare(w):
    cases=ROOT/"crates/rutis-loader/tests/fixtures"
    read=lambda name: json.loads((cases/f"patch-{name}.json").read_bytes())
    expected={case["name"]:case for case in read("expected")}
    named=read("cases")
    random=read("random-expected")
    def run(layers):
        source=w/"layers.json"
        data=json.dumps(layers).encode()
        source.write_bytes(data)
        p=invoke(w,"compose",source)
        assert source.read_bytes()==data
        assert p.returncode==0,p.stderr
        return json.loads(p.stdout)
    assert len(random)==120
    for case in named+random:
        result=run(case["layers"])
        reference=expected.get(case["name"],case)
        assert result["rows"]==reference["rows"],(case,result)
        assert len(result["warnings"])==reference["warnings"],(case,result)
    base=[{"insert":[{"id":"parent","group":True,"config":[{"id":"removed","name":"a"}]}]}]
    change=[{"id":"parent","config":[{"id":"raw","name":"b"}]},
            {"id":"parent","insert":[{"id":"live","name":"child"}]},{"id":"live","disabled":True}]
    user=[{"id":"live","config":{"__jsExpr":"with.title"}},{"id":"raw","disabled":True}]
    layers=[base,change,{"name":"user","patches":user}]
    result=run(layers)
    assert run(layers)==result
    p,r,c=result["origins"]
    assert (p["layer"],p["overridden"])==(0,{"config":1})
    assert (r["layer"],r["replaced"],r["parent"])==(1,True,"parent")
    assert c["overridden"]=={"disabled":1,"config":2} and c["layer"]==1
    assert result["warnings"][0]["layer"]=="user" and result["warnings"][0]["index"]==1
    print("PASS patch composition",len(named),"named cases,",len(random),"random, origins and repeat")

def cordis(w):
    sys.path.insert(0,str(ROOT/"cpp/tools"))
    from rutis_dev.cordis import read,Error
    count=0
    for file in sorted(FIXTURES.glob("*/cordis.patch.yml")):
        before=file.read_bytes()
        converted=read(file)
        actual=json.loads(json.dumps(converted).replace(file.parent.as_uri(),"file://<dir>"))
        expected=json.loads(file.with_name("cordis.patch.expected.json").read_bytes())
        assert actual==expected,(file,actual)
        assert file.read_bytes()==before
        count+=1
    assert count>=28,count
    for bad in ("- id: a\n  id: b","- id: &key here\n- id: *key","- !!python/tuple [a,b]","- insert: bad"):
        f=w/"bad.yml"
        f.write_text(bad)
        try: read(f)
        except Error: pass
        else: raise AssertionError(bad)
    print("PASS Cordis migration",count,"versions, expressions, invalid YAML")

if __name__=="__main__":
    with tempfile.TemporaryDirectory(prefix="rutis patches ") as tmp:
        if "--cordis" in sys.argv: cordis(Path(tmp))
        else: compare(Path(tmp))
