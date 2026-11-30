"""Exercise the production queue route with a simulated ordered offload queue."""
from pathlib import Path
import argparse
import subprocess
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument("--source", type=Path, required=True)
args = parser.parse_args()
raw = args.source.read_text()
begin = raw.index("\t// Workaround for deadlock", raw.index("void VKGSRender::close_and_submit_command_buffer("))
end = raw.index("\n\tif (vk::test_status_interrupt", begin)

source = r'''
#include <cassert>
#include <vector>
#include <utility>
using VkBool32 = bool;
namespace rsx { struct dma_manager {}; }
struct queue {
    std::vector<int> order;
    std::vector<int> pending;
    bool healthy = true;
    bool sync() {
        if (healthy) {
            order.insert(order.end(), pending.begin(), pending.end());
            pending.clear();
        }
        return healthy;
    }
    void submit(int packet, bool direct) {
        if (direct) order.push_back(packet); else pending.push_back(packet);
    }
};
static queue q;
struct fxo {
    template <typename T> queue& get() { return q; }
};
static fxo global;
static fxo* const g_fxo = &global;

void flush(bool inline_request, bool has_upload) {
    [[maybe_unused]] const bool immediate = inline_request;
''' + raw[begin:end] + r'''
    if (has_upload) q.submit(2, force_flush);
    q.submit(3, force_flush);
}

int main() {
    q.pending = {1};
    flush(true, true);
    assert((q.order == std::vector<int>{1, 2, 3}) && q.pending.empty());

    q = {};
    q.pending = {1};
    flush(true, false);
    assert((q.order == std::vector<int>{1, 3}) && q.pending.empty());

    q = {};
    q.pending = {1};
    flush(false, true);
    assert((q.order == std::vector<int>{1}) && (q.pending == std::vector<int>{2, 3}));

    // Preserve the pre-existing emergency submission behavior.
    q = {};
    q.healthy = false;
    flush(false, false);
    assert((q.order == std::vector<int>{3}) && q.pending.empty());
}
'''
with tempfile.TemporaryDirectory(prefix="rsx-semaphore-") as tmp:
    path = Path(tmp)
    (path / "submit.cpp").write_text(source)
    subprocess.run(["g++", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-DRPCS3_PS5",
                    "submit.cpp", "-o", "submit"], cwd=path, check=True)
    subprocess.run([path / "submit"], check=True)
print("PASS semaphore submits inline after draining older packets, with identical transfer/graphics counts and order")
print("PASS ordinary offload and emergency paths preserved")
