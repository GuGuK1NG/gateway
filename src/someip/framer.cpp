// SOME/IP over TCP 分帧器的实现
//
// ===========================================================================
//  这是 TODO 桩：所有函数都只返回默认值，测试现在是红的。
//  你的任务是把下面每个 TODO 换成正确实现，让 test_someip_framer 变绿。
//
//  需求与设计讨论见：M3.2.5_SOMEIP分帧讨论.md
//  契约见：          include/gateway/someip/framer.h
// ===========================================================================

#include "gateway/someip/framer.h"

#include <algorithm>

namespace gateway::someip {

namespace {

/// 大端读 32 位（和 message.cpp 里的 get_u32 一样，这里单独写一份，
/// 因为那个在匿名 namespace 里跨文件用不了）
inline std::uint32_t read_be32(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) |
            static_cast<std::uint32_t>(p[3]);
}

}  // namespace

// ---------------------------------------------------------------------------
//  构造
// ---------------------------------------------------------------------------

Framer::Framer() : Framer(Options{}) {}

Framer::Framer(Options options) : opts_(options) {
    // TODO: 防御性修正——max_message_size 小于 kHeaderSize 时改成 kHeaderSize
    //       （否则一条合法的最小报文都放不下，永远切不出来）
    if(opts_.max_message_size < kHeaderSize){
        opts_.max_message_size = kHeaderSize;
    }
}

// ---------------------------------------------------------------------------
//  喂数据
// ---------------------------------------------------------------------------

void Framer::feed(const std::uint8_t* data, std::size_t size) {
    // TODO:
    //   1. 如果 broken_：stats_.discarded_bytes += size; return;
    //   2. 如果 data == nullptr 或 size == 0：直接 return（别往 vector 里塞空指针）
    //   3. 把 [data, data + size) 追加到 buf_ 末尾
    //      （用 buf_.insert(buf_.end(), data, data + size)）
    //   4. 顺手做一次压缩：
    //        如果 pos_ > 0 且 pos_ >= buf_.size() / 2：
    //          buf_.erase(buf_.begin(), buf_.begin() + pos_);
    //          pos_ = 0;
    if(broken_){
        stats_.discarded_bytes += size;
        return;
    }
    if(data == nullptr || size == 0){
        return;
    }
    buf_.insert(buf_.end(), data, data + size);
    if(pos_ > 0 && pos_ >= buf_.size() / 2){
        buf_.erase(buf_.begin(), buf_.begin() + pos_);
        pos_ = 0;
    }
}

void Framer::feed(const std::vector<std::uint8_t>& data) {
    // TODO: 转调指针版
    feed(data.data(), data.size());
}

// ---------------------------------------------------------------------------
//  取报文
// ---------------------------------------------------------------------------

bool Framer::next(Message& out) {
    // TODO: 按这个循环写
    //
    //   if (broken_) return false;
    //
    //   while (buf_.size() - pos_ >= kHeaderSize) {
    //       const std::uint32_t length = read_be32(buf_.data() + pos_ + 4);
    //
    //       // ① Length 必须 >= kLengthBase(8)
    //       if (length < kLengthBase) {
    //           ++stats_.broken_streams;
    //           stats_.discarded_bytes += buffered();
    //           buf_.clear(); pos_ = 0; broken_ = true;
    //           return false;
    //       }
    //
    //       // ② 总长用 size_t 算，避免回绕
    //       const std::size_t total = static_cast<std::size_t>(length) + kLengthBase;
    //
    //       // ③ 超上限 -> 流损坏
    //       if (total > opts_.max_message_size) {
    //           ++stats_.broken_streams;
    //           stats_.discarded_bytes += buffered();
    //           buf_.clear(); pos_ = 0; broken_ = true;
    //           return false;
    //       }
    //
    //       // ④ 还不够一条 -> 等更多数据（不是错误！）
    //       if (buffered() < total) return false;
    //
    //       // ⑤ 切出来解码
    //       Message msg;
    //       const auto status = decode_message(buf_.data() + pos_, total, msg);
    //       pos_ += total;
    //
    //       if (status == DecodeStatus::Ok) {
    //           ++stats_.messages;
    //           out = std::move(msg);
    //           return true;
    //       }
    //       // 内容非法：边界还在，跳过这条继续
    //       ++stats_.decode_errors;
    //   }
    //   return false;
    if(broken_){
        return false;
    }
    while(buffered()>=kHeaderSize){
        const std::uint32_t length = read_be32(buf_.data() + pos_ + 4);
        //过小，损坏
        if(length < kLengthBase){
            ++stats_.broken_streams;
            stats_.discarded_bytes += buffered();
            buf_.clear();
            pos_ = 0;
            broken_ = true;
            return false;
        }
        const std::size_t total = static_cast<std::size_t>(length) + kLengthBase;
        //过大，损坏
        if(total > opts_.max_message_size){
            ++stats_.broken_streams;
            stats_.discarded_bytes += buffered();
            buf_.clear();
            pos_ = 0;
            broken_ = true;
            return false;
        }
        if(buffered() < total){
            return false;
        }
        Message msg;
        const auto status = decode_message(buf_.data() + pos_, total, msg);
        pos_ += total;
        if(status == DecodeStatus::Ok){
            ++stats_.messages;
            out = std::move(msg);
            return true;
        }
        else{
            ++stats_.decode_errors;
            continue;
        }
    }
    return false;
}

std::vector<Message> Framer::take_all() {
    // TODO: 循环调用 next() 直到返回 false，把结果收集到 vector 里
    std::vector<Message> result;
    Message msg;
    while(next(msg)){
        result.push_back(std::move(msg));
    }
    return result;
}

// ---------------------------------------------------------------------------
//  重置
// ---------------------------------------------------------------------------

void Framer::reset() noexcept {
    // TODO: 清空缓冲区、pos_ 归零、broken_ 置 false。
    //       **不要**清 stats_（reset_stats 是另一个函数）。
    buf_.clear();
    pos_ = 0;
    broken_ = false;
}

}  // namespace gateway::someip