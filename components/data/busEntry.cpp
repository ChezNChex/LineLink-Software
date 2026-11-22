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

void busArray::update(){
    for (std::vector<busEntry>::iterator it = Array.begin(); it != Array.end(); it++){
        it->eta -= 1;
        if (it->eta <= -1){
            std::vector<busEntry> newArray (Array.begin() + 1, Array.end());
            Array.clear();
            Array.assign(newArray.begin(), newArray.end());
            it = Array.begin();
            it->eta -= 1;
        }
    }
}