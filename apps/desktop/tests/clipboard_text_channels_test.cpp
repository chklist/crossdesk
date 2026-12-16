#include "features/clipboard/clipboard_text_channels.h"

#include <iostream>
#include <string>
#include <vector>

using namespace crossdesk;
namespace clip = crossdesk::web_clipboard;
using Channels = ClipboardTextChannels;
using State = Channels::WriteState;

#define CHECK(condition)                                              \
  do {                                                                \
    if (!(condition)) {                                               \
      std::cerr << "Line " << __LINE__ << ": " #condition << "\n";    \
      return 1;                                                       \
    }                                                                 \
  } while (false)

int main() {
  Channels channels;
  const std::string remote = "lan/example";
  std::vector<std::string> sent;
  const auto send = [&](std::string_view data) {
    sent.emplace_back(data);
    return true;
  };

  // Legacy peers must receive raw UTF-8, never binary control packets.
  channels.SetSupport(remote, false);
  CHECK(!channels.StartWrite(remote, 1));
  CHECK(channels.Send(remote, "old peer", send) == Channels::SendResult::Sent);
  CHECK(sent.size() == 1 && sent.front() == "old peer");
  CHECK(channels.Send(remote, std::string(kMaxClipboardBytes + 1, 'a'), send) ==
         Channels::SendResult::PeerLimit);
  CHECK(!channels.ProtectLocalCopy(remote, 1));
  CHECK(!Channels::StartsText(clip::Frame(clip::kWriteStatus, 1)));
  CHECK(!Channels::StartsText(clip::Frame(clip::kCopyChanged, 1)));
  CHECK(!Channels::StartsText(std::string("a\0b", 3)));

  // Chunking and write receipts are negotiated independently.
  channels.SetSupport(remote, true);
  CHECK(!channels.StartWrite(remote, 2));
  sent.clear();
  const std::string large(4 * 1024 * 1024, 'x');
  CHECK(channels.Send(remote, large, send) == Channels::SendResult::Sent);
  CHECK(channels.Send(remote, large + "x", send) == Channels::SendResult::TooLarge);
  CHECK(sent.size() > 1 && Channels::StartsText(sent.front()));
  CHECK(!Channels::StartsText(sent.back()));
  Channels::Value value;
  for (size_t index = 0; index < sent.size(); ++index) {
    value = channels.Receive(remote, sent[index], 1, 1, {5 + index, 7 + index});
    if (index + 1 != sent.size()) CHECK(value.text.empty());
  }
  CHECK(value.text == large && !value.request);
  CHECK(value.local.change == 5 && value.local.revision == 7);

  // A reconnect, focus change or sync toggle invalidates partial writes.
  const auto first = clip::Frame(clip::kText, 10, 4, 0, "ab");
  const auto last = clip::Frame(clip::kText, 10, 4, 2, "cd");
  CHECK(channels.Receive(remote, first, 1, 1, {}).text.empty());
  CHECK(channels.Receive(remote, last, 1, 2, {}).text.empty());
  CHECK(channels.Receive(remote, first, 1, 2, {}).text.empty());
  CHECK(channels.Receive(remote, last, 2, 2, {}).text.empty());
  CHECK(channels.Receive(remote, first, 2, 2, {}).text.empty());
  channels.Forget(remote);
  CHECK(value.connection.expired());
  CHECK(channels.Receive(remote, last, 2, 2, {}).text.empty());

  channels.SetSupport(remote, true, true);
  const auto receipt = channels.StartWrite(remote, 3);
  CHECK(receipt && receipt->id && !channels.LastWrite(remote, 2));
  sent.clear();
  CHECK(channels.Send(remote, "short", send, receipt->id) == Channels::SendResult::Sent);
  CHECK(sent.size() == 1 && clip::Read32(sent.front().data() + 4) == receipt->id);
  value = channels.Receive(remote, sent.front(), 2, 2, {8, 9});
  CHECK(value.text == "short" && value.request == receipt->id);
  channels.RecordApplied(remote, receipt->id, {9, 10});
  CHECK(channels.StillApplied(remote, receipt->id, {9, 10}));
  CHECK(!channels.StillApplied(remote, 0, {9, 10}));
  CHECK(!channels.StillApplied(remote, receipt->id, {10, 10}));
  CHECK(!channels.StillApplied(remote, receipt->id, {9, 11}));
  channels.Acknowledge("other", receipt->id, true);
  CHECK(receipt->state == State::Pending);
  receipt->state = State::TimedOut;
  channels.Acknowledge(remote, receipt->id, true);
  CHECK(receipt->state == State::Applied);
  const auto newer = channels.StartWrite(remote, 4);
  channels.Acknowledge(remote, receipt->id, true);
  CHECK(receipt->state == State::Rejected && newer->state == State::Pending);
  channels.SupersedeWrite(remote);
  CHECK(newer->state == State::Rejected && !channels.LastWrite(remote, 4));

  // Consume one obsolete desktop write, without vetoing explicit mobile writes.
  const auto notice = channels.ProtectLocalCopy(remote, 11);
  CHECK(notice);
  channels.ConfirmLocalCopy(remote, notice + 1);
  CHECK(channels.Receive(remote, "stale", 2, 2, {10, 11}).superseded);
  CHECK(!channels.Receive(remote, "current", 2, 2, {10, 11}).superseded);
  channels.ConfirmLocalCopy(remote, channels.ProtectLocalCopy(remote, 12));
  CHECK(!channels.Receive(remote, "confirmed", 2, 2, {11, 12}).superseded);
  channels.SetSupport(remote, true, true, true);
  CHECK(!channels.ProtectLocalCopy(remote, 13));
  CHECK(!channels.Receive(remote, "explicit", 2, 2, {12, 13}).superseded);
  // Peers can disable write receipts mid-session through a HostInfo refresh.
  const auto disabled = channels.StartWrite(remote, 5);
  channels.SetSupport(remote, true, false);
  CHECK(disabled && disabled->state == State::Rejected);
  CHECK(!channels.LastWrite(remote, 5) && !channels.StartWrite(remote, 6));
  sent.clear();
  CHECK(channels.Send(remote, "raw", send) == Channels::SendResult::Sent);
  CHECK(sent.size() == 1 && sent.front() == "raw");

  channels.SetSupport(remote, true, true);
  const auto outstanding = channels.StartWrite(remote, 6);
  channels.Forget(remote);
  CHECK(outstanding && outstanding->state == State::Rejected);
  CHECK(!channels.StillApplied(remote, receipt->id, {9, 10}));
}
