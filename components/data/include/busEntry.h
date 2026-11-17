#pragma once
#include <string>
#include <vector>
#include <algorithm>

struct busEntry {
    std::string route;
    int eta;
};

class busArray{
    std::vector<busEntry> Array;
    public:
    void setEntry(std::string newRoute, int newETA);
    std::string getRoute(int index);
    int getETA(int index);
    void clear();
    int size();
    void sort();
    void update();
};
