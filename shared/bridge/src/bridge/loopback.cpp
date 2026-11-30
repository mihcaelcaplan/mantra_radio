#include "bridge/loopback.h"

#include <cstring>

namespace bridge {

LoopbackLink::LoopbackLink() {
  master_.link = this;
  slave_.link = this;
  std::memset(armed_, 0, sizeof(armed_));
  std::memset(toSlave_, 0, sizeof(toSlave_));
}

bool LoopbackLink::Master::transfer(const uint8_t* tx, uint8_t* rx, uint32_t) {
  LoopbackLink& l = *link;
  if (!l.ready_) {
    l.stats_.notReady++;
    return false;
  }
  l.ready_ = false;  // CS falling edge
  const uint32_t k = l.stats_.transfers++;

  uint8_t out[kTransferSize];
  std::memcpy(out, tx, kTransferSize);
  if (l.fault_ && !l.fault_(Dir::MasterToSlave, out, kTransferSize, k, l.faultCtx_))
    std::memset(out, 0, kTransferSize);  // CS still rose: the slave gets an RX

  std::memcpy(rx, l.armed_, kTransferSize);
  if (l.fault_ && !l.fault_(Dir::SlaveToMaster, rx, kTransferSize, k, l.faultCtx_))
    std::memset(rx, 0, kTransferSize);

  if (l.pending_) l.stats_.overruns++;
  std::memcpy(l.toSlave_, out, kTransferSize);
  l.pending_ = true;
  return true;
}

void LoopbackLink::Slave::arm(const uint8_t* tx) {
  std::memcpy(link->armed_, tx, kTransferSize);
  link->ready_ = true;
}

bool LoopbackLink::Slave::poll(uint8_t* rx) {
  if (!link->pending_) return false;
  std::memcpy(rx, link->toSlave_, kTransferSize);
  link->pending_ = false;
  return true;
}

}  // namespace bridge
