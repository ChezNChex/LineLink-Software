#pragma once

#include <cstddef>
#include <string>
#include <vector>

struct busEntry {
    std::string route;
    int eta;
};

class busArray {
    std::vector<busEntry> Array;

  public:
    void setEntry(const std::string& newRoute, int newETA);
    /** Route at index, or "N/A" when the index is out of range. */
    std::string getRoute(int index) const;
    /** ETA in minutes at index, or -1 when the index is out of range. */
    int getETA(int index) const;
    void clear();
    int size() const;
    /** Sort soonest-first. Entries with equal ETA keep their page order. */
    void sort();
};
