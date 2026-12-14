// SDK entry points Mario + Rabbids Kingdom Battle imports and the Astral Chain runtime had no override for.
#include <stdint.h>
#include <string.h>

#include "cpu.h"
#include "host.h"

// nn::oe::GetDisplayVersion(DisplayVersion *out): char name[16], from control.nacp
static void ov_display_version(Cpu *c) {
    char v[16] = "1.9.5";
    memcpy((void *)(uintptr_t)c->x[0], v, sizeof v);
}
HOST_OVERRIDE("_ZN2nn2oe17GetDisplayVersionEPNS0_14DisplayVersionE", ov_display_version);

// nn::aoc::CountAddOnContent(): nn::aoc::ListAddOnContent (ov_system.c) lists none
static void ov_aoc_count(Cpu *c) { c->x[0] = 0; }
HOST_OVERRIDE("_ZN2nn3aoc17CountAddOnContentEv", ov_aoc_count);

// nn::ec::ShowShopAddOnContentList(ApplicationId): the eShop page of the game's add-on content
static void ov_show_shop(Cpu *c) {
    (void)c;
    rt_log("ec: the game asked for its eShop page; there is none here");
}
HOST_OVERRIDE("_ZN2nn2ec24ShowShopAddOnContentListENS_13ApplicationIdE", ov_show_shop);
