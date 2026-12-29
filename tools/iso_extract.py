import sys, os, pycdlib
iso = pycdlib.PyCdlib(); iso.open(sys.argv[1]); out = sys.argv[2]
for root, dirs, files in iso.walk(iso_path='/'):
    for f in files:
        src = (root.rstrip('/') + '/' + f)
        dst = os.path.join(out, src.lstrip('/').split(';')[0])
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        iso.get_file_from_iso(dst, iso_path=src)
        print(src, os.path.getsize(dst))
