#include "wsm/storage_disk.hpp"
#include <cstdio>
#include <cstdlib>
using namespace wsm::runtime::storage;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)
int main() {
    DevDisk d; d.image = "C:\\Users\\a b\\dev.raw"; d.format = "raw"; d.size_gib = 8;
    auto a = qemu_img_create_args(d);
    CHECK(a.size() == 5 && a[0] == "create" && a[3] == "C:/Users/a b/dev.raw" && a[4] == "8G");
    d.format = "vhdx"; CHECK(qemu_img_create_args(d).size() == 7);
    CHECK(!valid_format("exe") && valid_format("qcow2"));
    d.format = "qcow2";
    auto at = attach_commands(d);
    CHECK(at.size() == 2);
    CHECK(at[0].find("\"driver\":\"qcow2\"") != std::string::npos);
    CHECK(at[0].find("C:/Users/a b/dev.raw") != std::string::npos);
    CHECK(at[1].find("usb-storage") != std::string::npos && at[1].find("wsmdev0-dev") != std::string::npos);
    auto dt = detach_commands(d);
    CHECK(dt[0].find("device_del") != std::string::npos && dt[1].find("blockdev-del") != std::string::npos);
    auto cp = cold_plug_extra_args(d, 9);
    CHECK(cp.size() == 4 && cp[3] == "virtio-blk-pci,drive=wsmdev0,addr=0x9");
    CHECK(qmp_ok("{\"return\": {}}") && !qmp_ok("{\"error\": {\"class\": \"x\"}}"));
    CHECK(is_attached("{\"return\":[{\"inserted\":{\"node-name\": \"wsmdev0\"}}]}", d));
    CHECK(!is_attached("{\"return\":[]}", d));
    CHECK(owner(true, true) == Owner::Mac && owner(false, false) == Owner::Windows && owner(true, false) == Owner::None);
    CHECK(guest_format_command("x;y rm").find("x;y") == std::string::npos);
    CHECK(json_escape("a\"b\\c") == "a\\\"b\\\\c");
    CHECK(guest_eject_command().find("diskutil eject") != std::string::npos);
    std::puts("storage_disk tests passed");
    return 0;
}
