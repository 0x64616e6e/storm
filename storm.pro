TEMPLATE = subdirs
SUBDIRS = core stormd storm tests
core.subdir = src/core
stormd.subdir = src/stormd
storm.subdir = src/storm
stormd.depends = core
storm.depends = core
tests.depends = core
