// The records of the Addon object that the workshop code reads and writes: the subscribed list node, the record slot 14 takes, the
// details block of the Steam UGC query and the node of the list of ids that are not GMAs. Layouts are the stock ones, because the
// game's modules walk the lists directly.
#pragma once
#include "subsystem_objects.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace g64fs {

// A record of the subscribed list (slot 6), 0xd0 bytes with the list links. The workshop code fills the first three strings with the
// addon's file, its cache path and its title, the fourth with an error text.
struct SubscribedAddon {
    ListNode links;
    std::string name;                 // +0x10
    std::string cachePath;            // +0x30
    std::string title;                // +0x50
    std::string error;                // +0x70: an addon with an error is not mounted
    uint32_t size;                    // +0x90
    uint32_t reserved94;
    uint64_t workshopId;              // +0x98
    uint64_t reservedA0;
    uint64_t reservedA8;
    uint32_t reservedB0;
    uint64_t reservedB8;
    uint32_t reservedC0;
    uint8_t flagC4, flagC5, flagC6, flagC7, flagC8;   // +0xc4..: C5 = details known, C4 = file downloaded, C7 = may be deleted when it is bad
    uint8_t padding[7];
};
static_assert(sizeof(SubscribedAddon) == 0xd0, "the node size of the stock list");
static_assert(offsetof(SubscribedAddon, name) == 0x10 && offsetof(SubscribedAddon, cachePath) == 0x30 && offsetof(SubscribedAddon, title) == 0x50 &&
                  offsetof(SubscribedAddon, error) == 0x70 && offsetof(SubscribedAddon, workshopId) == 0x98 && offsetof(SubscribedAddon, flagC4) == 0xc4,
              "the layout the stock callers read");

// The record slots 14, 31 and 32 take: the same fields at the offsets of the stock source (the id at +0x88, the flags at +0xb4).
struct SubscriptionRecord {
    std::string name;                 // +0
    std::string cachePath;            // +0x20
    std::string title;                // +0x40
    std::string error;                // +0x60
    uint32_t size;                    // +0x80
    uint32_t size2;                   // +0x84
    uint64_t workshopId;              // +0x88
    uint64_t field90;
    uint64_t field98;
    uint32_t fieldA0;
    uint64_t fieldA8;
    uint32_t fieldB0;
    uint8_t flagB4, flagB5, flagB6, flagB7, flagB8;
};
static_assert(offsetof(SubscriptionRecord, workshopId) == 0x88 && offsetof(SubscriptionRecord, flagB4) == 0xb4, "the layout of the stock record");

// The record of a subscribed node is the record slot 14 takes, shifted by the list links: the stock code hands `node + 0x10` to
// functions that take a record.
static_assert(offsetof(SubscribedAddon, size) - sizeof(ListNode) == offsetof(SubscriptionRecord, size) &&
                  offsetof(SubscribedAddon, workshopId) - sizeof(ListNode) == offsetof(SubscriptionRecord, workshopId) &&
                  offsetof(SubscribedAddon, flagC4) - sizeof(ListNode) == offsetof(SubscriptionRecord, flagB4) &&
                  offsetof(SubscribedAddon, reservedB8) - sizeof(ListNode) == offsetof(SubscriptionRecord, fieldA8),
              "a subscribed node holds a subscription record after its links");
inline const SubscriptionRecord& recordOf(const SubscribedAddon& node) {
    return *reinterpret_cast<const SubscriptionRecord*>(reinterpret_cast<const char*>(&node) + sizeof(ListNode));
}

// SteamUGCDetails_t as Steam fills it for one item (x64, 8-byte packing). The stock code keeps the whole 0x2638 bytes of the
// struct in the details list (slot 26) and passes it to slot 25 and to slot 19; the fields below are the ones it reads.
struct UgcDetails {
    uint64_t publishedFileId;         // +0
    int32_t result;                   // +8
    int32_t fileType;                 // +0xc: 0 is a community item
    uint32_t creatorAppId;            // +0x10
    uint32_t consumerAppId;           // +0x14
    char title[129];                  // +0x18
    char description[8000];           // +0x99
    uint64_t ownerSteamId;            // +0x1fe0
    uint32_t timeCreated;             // +0x1fe8
    uint32_t timeUpdated;             // +0x1fec
    uint32_t timeAddedToUserList;     // +0x1ff0
    int32_t visibility;               // +0x1ff4
    bool banned;                      // +0x1ff8
    uint8_t rest[0x2638 - 0x1ff9];    // acceptedForUse, tags, file handles, file name, size, urls, votes, children
};
static_assert(sizeof(UgcDetails) == 0x2638 && offsetof(UgcDetails, title) == 0x18 && offsetof(UgcDetails, timeCreated) == 0x1fe8 &&
                  offsetof(UgcDetails, timeAddedToUserList) == 0x1ff0 && offsetof(UgcDetails, banned) == 0x1ff8,
              "SteamUGCDetails_t");

// A node of the list at +0x68 (slot 7): a subscribed workshop item that is not a GMA (a save, a dupe or a demo). The id is at +0x58 of
// the node, where slot 12 reads it.
struct NonAddonItemNode {
    ListNode links;
    std::string title;                // +0x10
    std::string type;                 // +0x30: "save", "dupe" or "demo"
    uint32_t reserved50;
    uint64_t workshopId;              // +0x58
    uint64_t reserved60;
    uint8_t rank;                     // +0x68: 2 dupe, 3 save, 4 demo
    uint8_t flag69;
    uint8_t padding[6];
};
static_assert(sizeof(NonAddonItemNode) == 0x70 && offsetof(NonAddonItemNode, workshopId) == 0x58 && offsetof(NonAddonItemNode, rank) == 0x68,
              "the node of the stock list");

}   // namespace g64fs
