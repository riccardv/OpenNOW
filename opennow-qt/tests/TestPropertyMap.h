#pragma once

#include <QQmlPropertyMap>

// This fixture adds no meta-object members and uses QQmlPropertyMap's meta-object.
class TestPropertyMap final : public QQmlPropertyMap
{
public:
    TestPropertyMap() : QQmlPropertyMap(this, nullptr) {}
};
