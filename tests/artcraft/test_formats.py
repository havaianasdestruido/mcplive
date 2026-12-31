import json, pathlib, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2]/"tools/artcraft"))
import formats
def test_registry():
    d = formats.load(); assert d["schema"] == 1 and len(d["apps"]) >= 12
    assert any(a["id"]=="photocraft" for a in formats.app_for("x.psd"))
    assert any(b["id"]=="otio" for b in d["bridges"])
if __name__ == "__main__": test_registry(); print("ok")
