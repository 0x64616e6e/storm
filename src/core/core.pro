include(../../common.pri)
TEMPLATE = lib
CONFIG += staticlib
TARGET = stormcore
QT = core concurrent
HEADERS += topology.h rawinputs.h build.h layout.h capabilities.h plan.h runner.h \
           collect.h engine.h watcher.h protocol.h format.h fstab.h ext.h
SOURCES += topology.cpp build.cpp layout.cpp capabilities.cpp plan.cpp runner.cpp \
           collect.cpp engine.cpp watcher.cpp format.cpp fstab.cpp ext.cpp
