include(../common.pri)
TEMPLATE = app
TARGET = tst_core
QT = core concurrent network testlib
CONFIG += console testcase no_testcase_installs
HEADERS += ../src/stormd/jobs.h ../src/stormd/service.h
SOURCES += tst_core.cpp ../src/stormd/jobs.cpp ../src/stormd/service.cpp
LIBS += -L$$OUT_PWD/../src/core -lstormcore
PRE_TARGETDEPS += $$OUT_PWD/../src/core/libstormcore.a
