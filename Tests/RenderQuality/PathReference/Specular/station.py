"""Give isolated Cooked binaries one stable absolute resource path during replay.

Asset ids derived from *absolute* Cooked filenames participate in Direct draw
order. Merely copying the same scene to two run directories can change which
material wins equal depth at an edge. An exclusive Windows directory rename
mounts one fresh, hashed stage without editing, deleting or linking any asset.
The application exits before its exact stage returns to the run archive.
"""
from contextlib import contextmanager
import hashlib
import os
from pathlib import Path
import re
import stat
import time

ROOT = Path(__file__).resolve().parents[4]
HOME = ROOT/"build/Reference"
LIVE = HOME/"_RoomSensor"
ROOM = Path("Assets/AuthoredLivingRoomCooked")


def check(ok, reason):
    if not ok:
        raise RuntimeError(reason)


def regular(path):
    info = path.lstat()
    check(not path.is_symlink() and not (getattr(info,"st_file_attributes",0) & stat.FILE_ATTRIBUTE_REPARSE_POINT)
          and path.resolve(strict=True)==path, "Redirected sensor stage: "+str(path))
    return info


def inventory(root):
    result = {}
    check(stat.S_ISDIR(regular(root).st_mode), "Invalid sensor root")
    pending = [root]
    while pending:
        for p in pending.pop().iterdir():
            info = regular(p)
            if stat.S_ISDIR(info.st_mode):
                pending.append(p)
                continue
            check(stat.S_ISREG(info.st_mode) and info.st_nlink==1,"Unexpected sensor input "+str(p))
            with p.open("rb") as f:
                result[p.relative_to(root).as_posix()] = hashlib.file_digest(f,"sha256").hexdigest()
    return result


def check_path(path):
    check(os.name=="nt" and HOME == ROOT/"build/Reference" and LIVE==HOME/"_RoomSensor" and
          path.is_absolute() and path.parent.parent==HOME and
          re.fullmatch("spec-[a-z0-9-]{1,31}",path.parent.name) and path.name in ("app","original"),
          "Expected a local specular study under build/Reference")
    for p in (ROOT,ROOT/"build",HOME,path.parent):
        check(stat.S_ISDIR(regular(p).st_mode), "Invalid sensor parent")
    check(not os.path.lexists(path.parent/"result.json"),"Cannot remount a recorded experiment")


def substitute_room(app, files, source, pins):
    """Install a verified material variant into this new stage, never the stock sample."""
    check_path(app)
    check(app.name=="app" and source.parent.parent==HOME and source.name==ROOM.name and
          re.fullmatch("spec-[a-z0-9-]{1,31}",source.parent.name) and source.parent!=app.parent and
          source.parent/"result.json" in pins and inventory(app)==files, "Wrong study package")
    content = inventory(source)
    check(content.keys()==inventory(app/ROOM).keys() and
          all(pins[source/k]==v for k,v in content.items()), "Unexpected room manifest")
    for name,h in content.items():
        target = app/ROOM/name
        key = target.relative_to(app).as_posix()
        if files[key]==h:
            continue
        data = (source/name).read_bytes()
        check(hashlib.sha256(data).hexdigest()==h and stat.S_ISREG(regular(target).st_mode),
              "Modified or redirected asset")
        target.write_bytes(data)
        files[key] = h
    check(inventory(app)==files, "Incomplete material stage")


def relocate(archive, identity, *, returning):
    """Windows may briefly hold a newly copied executable open. Never replace a directory."""
    source, dest = (LIVE,archive) if returning else (archive,LIVE)
    for delay in (0,.05,.1,.2,.4,.8,1.6,3.2,4):
        if delay:
            time.sleep(delay)
        check_path(archive)
        check(not os.path.lexists(dest) and os.path.samestat(regular(source),identity),
              "Occupied sensor destination or source identity changed")
        try:
            source.rename(dest)
            return
        except PermissionError as error:
            if getattr(error,"winerror",None) not in (5,32,33) or delay==4:
                raise


@contextmanager
def activate(path, files):
    """Mount a freshly constructed stage, never an earlier run or a user directory."""
    check_path(path)
    check("RenderVerseSamplesCooked.exe" in files and (ROOM/"catalog.json").as_posix() in files and
          (ROOM/"renderverse-samples.json").as_posix() in files and inventory(path)==files,
          "Missing or unexpected replay input")
    check(not os.path.lexists(LIVE), "Active or interrupted room sensor, never overwrite it")
    identity = path.stat()
    # Windows rename, intentionally without replacement or a cross-volume fallback.
    relocate(path,identity,returning=False)
    try:
        check(os.path.samestat(regular(LIVE),identity), "Wrong sensor directory")
        yield LIVE
    finally:
        check_path(path)
        check(not os.path.lexists(path) and os.path.samestat(regular(LIVE),identity) and
              inventory(LIVE)==files,"Changed run stage, leave the sensor for inspection")
        relocate(path,identity,returning=True)
        check(os.path.samestat(regular(path),identity),"Archive identity changed")


def archived_room(folder, reported):
    """Inspect only this experiment's snapshot, never another process's live directory."""
    root = Path(reported)
    if root!=LIVE/ROOM:
        return root
    folder = Path(folder)
    expected = folder.parent/"app"/ROOM
    check(folder.parent.parent==HOME and re.fullmatch("spec-[a-z0-9-]{1,31}", folder.parent.name) and
          folder.resolve(strict=True)==folder, "Unexpected sensor observation")
    if expected.exists():
        regular(expected)
        return expected
    # Only while capturing. Once the result exists, a missing archive is fatal.
    check(not os.path.lexists(folder.parent/"result.json"),"Missing immutable stage")
    regular(root)
    return root
