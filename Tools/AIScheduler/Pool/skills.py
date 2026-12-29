"""Decode the immutable skill rows included with a pool attempt."""
import hashlib
import json

def from_context(path):
    skills={}
    for line in path.read_text(encoding="utf-8-sig").split("\n"):
        if not line.startswith("skill\t"):
            continue
        _,name,stamp,encoded=line.split("\t")
        content=json.loads(encoded)
        if name in skills or not isinstance(content,str) or hashlib.sha256(content.encode()).hexdigest()!=stamp:
            raise ValueError("Invalid skill snapshot: "+name)
        skills[name]={"sha256":stamp,"content":content}
    return skills
