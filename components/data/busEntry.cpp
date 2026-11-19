#include "busEntry.h"

#include <algorithm>

void busArray::setEntry(const std::string& newRoute, int newETA)
{
    busEntry entry;
    entry.route = newRoute;
    entry.eta = newETA;
    Array.push_back(entry);
}

std::string busArray::getRoute(int index) const
{
    if (index < 0 || static_cast<size_t>(index) >= Array.size()) {
        return "N/A";
    }
    return Array[static_cast<size_t>(index)].route;
}

int busArray::getETA(int index) const
{
    if (index < 0 || static_cast<size_t>(index) >= Array.size()) {
        return -1;
    }
    return Array[static_cast<size_t>(index)].eta;
}

void busArray::clear()
{
    Array.clear();
}

int busArray::size() const
{
    return static_cast<int>(Array.size());
}

void busArray::sort()
{
    std::stable_sort(Array.begin(), Array.end(),
                     [](const busEntry& a, const busEntry& b) { return a.eta < b.eta; });
}
