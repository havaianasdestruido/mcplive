import pathlib, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2]/"tools/artcraft"))
import otio_bridge as b
m = b.manifest("seq1", ["b.mp4","a.wav"]); assert b.validate(m)
assert m["media"] == ["a.wav","b.mp4"] and "effects" in m["lossy"]
print("ok")
