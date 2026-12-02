# chanfs: a remote filesystem over a file channel (chanfs.c,
# include/chanfs_proto.h); its test: test/test_chanfs.py
#
# The library's objects go into it, not a link to libfuse3.so: chanfs is
# installed on its own, beside the system's libfuse, and needs nothing of
# this tree but fusermount3 (the system's will do) at run time.
executable('chanfs', 'chanfs.c',
           objects: libfuse.extract_all_objects(recursive: true),
           include_directories: include_dirs,
           dependencies: [ thread_dep, deps ],
           install: true)
