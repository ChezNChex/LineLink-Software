#pragma once
#include <string>
#include <vector>
#include <algorithm>

struct busEntry {
    std::string route;
    int eta;
    bool gpsLost;   // the bus's live location is unknown (shows the GPS-lost icon)
};

class busArray{
    std::vector<busEntry> Array;
    public:
    void setEntry(std::string newRoute, int newETA, bool gpsLost = false);
    std::string getRoute(int index);
    int getETA(int index);
    bool getGpsLost(int index);
    void clear();
    int size();
    void sort();
    void update();
};
