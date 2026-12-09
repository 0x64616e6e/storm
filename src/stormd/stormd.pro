include(../../common.pri)
TEMPLATE = app
TARGET = stormd
QT = core concurrent network
CONFIG += console
HEADERS += service.h jobs.h
SOURCES += main.cpp service.cpp jobs.cpp
LIBS += -L$$OUT_PWD/../core -lstormcore
PRE_TARGETDEPS += $$OUT_PWD/../core/libstormcore.a
