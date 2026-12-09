include(../common.pri)
TEMPLATE = app
TARGET = tst_core
QT = core concurrent network testlib
CONFIG += console testcase no_testcase_installs
HEADERS += ../src/stormd/jobs.h
SOURCES += tst_core.cpp ../src/stormd/jobs.cpp
LIBS += -L$$OUT_PWD/../src/core -lstormcore
PRE_TARGETDEPS += $$OUT_PWD/../src/core/libstormcore.a
