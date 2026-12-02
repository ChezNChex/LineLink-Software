#include <vector>
#include <string>
#include <algorithm>
#include "busEntry.h"

void busArray::setEntry(std::string newRoute, int newETA, bool gpsLost){
    busEntry entry;
    entry.route = newRoute;
    entry.eta = newETA;
    entry.gpsLost = gpsLost;
    Array.push_back(entry);
}

std::string busArray::getRoute(int index) {
    if (index >= Array.size()){
        return "N/A";
    }
    std::vector<busEntry>::iterator it = Array.begin() + index;
    return it->route;
}

int busArray::getETA(int index) {
    if (index >= Array.size()){
        return -1;
    }
    std::vector<busEntry>::iterator it = Array.begin() + index;
    return it->eta;
}

bool busArray::getGpsLost(int index) {
    if (index >= Array.size()){
        return false;
    }
    return Array[index].gpsLost;
}

void busArray::clear() {
    Array.clear();
}

int busArray::size() {
    return Array.size();
}

void busArray::sort(){
    std::sort(Array.begin(), Array.end(), [](const busEntry& a, const busEntry& b) {return a.eta < b.eta;});
}

// One minute has passed: every ETA counts down by one, and buses whose time has
// passed are removed (any number of them, including the last one on the list).
void busArray::update(){
    for (busEntry& entry : Array){
        entry.eta -= 1;
    }
    Array.erase(std::remove_if(Array.begin(), Array.end(),
                               [](const busEntry& entry) { return entry.eta < 0; }),
                Array.end());
}