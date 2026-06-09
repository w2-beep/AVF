// Bin — Element container. Owns children and propagates state changes / bus
// messages between them and the parent.
#pragma once

#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "avf/core/element.h"

namespace avf {

class Bin : public Element {
 public:
    explicit Bin(std::string name);

    // Add takes ownership of the child element.
    Result<void> add(ElementPtr child);
    Result<void> remove(const std::string& name);

    [[nodiscard]] Element* find_child(const std::string& name) const;
    [[nodiscard]] const std::vector<ElementPtr>& children() const noexcept { return children_; }

 protected:
    StateChangeReturn change_state_null_to_ready()      override;
    // Paused 不是给"暂停"用的状态,而是给**"已准备好但时钟未跑"这个特定语义用的。
    // "暂停"是 Paused 的一个应用场景,不是它的定义。
    StateChangeReturn change_state_ready_to_paused()    override;
    StateChangeReturn change_state_paused_to_playing()  override;
    StateChangeReturn change_state_playing_to_paused()  override;
    StateChangeReturn change_state_paused_to_ready()    override;
    StateChangeReturn change_state_ready_to_null()      override;

 private:
    StateChangeReturn propagate(State target, bool reverse_order);

    mutable std::mutex                  children_lock_;
    std::vector<ElementPtr>             children_;
    std::unordered_map<std::string, size_t> name_index_;
};

}  // namespace avf
