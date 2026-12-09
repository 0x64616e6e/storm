include(../../common.pri)
TEMPLATE = app
TARGET = storm
QT = core gui widgets concurrent network
HEADERS += backend.h mainwindow.h partitionmap.h
SOURCES += main.cpp backend.cpp mainwindow.cpp partitionmap.cpp
LIBS += -L$$OUT_PWD/../core -lstormcore
PRE_TARGETDEPS += $$OUT_PWD/../core/libstormcore.a
