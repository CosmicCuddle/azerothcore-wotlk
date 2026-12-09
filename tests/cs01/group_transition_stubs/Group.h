#pragma once
#include "GroupReference.h"
#include "GroupRefMgr.h"
#include <functional>
class Group {
    GroupRefMgr members;
public:
    std::function<void()> afterInsert;
    void LinkMember(GroupReference* ref) {
        members.insertFirst(ref);
        if (afterInsert) afterInsert();
    }
    GroupReference* GetFirstMember() { return members.getFirst(); }
};
