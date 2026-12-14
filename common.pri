CONFIG += c++17 warn_on
CONFIG -= debug_and_release
QMAKE_CXXFLAGS_WARN_ON += -Wno-missing-field-initializers
INCLUDEPATH += $$PWD/src
