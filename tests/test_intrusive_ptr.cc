#include <gtest/gtest.h>

#include "avf/core/intrusive_ptr.h"
#include "avf/core/mini_object.h"

namespace {

class Counted : public avf::MiniObject {
 public:
    explicit Counted(int* destroyed_counter) : destroyed_counter_(destroyed_counter) {}
    ~Counted() override { if (destroyed_counter_) ++(*destroyed_counter_); }

 private:
    int* destroyed_counter_;
};

}  // namespace

TEST(IntrusivePtr, AdoptedConstructionStartsWithOneRef) {
    int destroyed = 0;
    {
        auto p = avf::make_intrusive<Counted>(&destroyed);
        EXPECT_EQ(p->refcount(), 1);
    }
    EXPECT_EQ(destroyed, 1);
}

TEST(IntrusivePtr, CopyIncrementsAndDestructorDecrements) {
    int destroyed = 0;
    auto p1 = avf::make_intrusive<Counted>(&destroyed);
    EXPECT_EQ(p1->refcount(), 1);
    {
        auto p2 = p1;
        EXPECT_EQ(p1->refcount(), 2);
        EXPECT_EQ(p2->refcount(), 2);
    }
    EXPECT_EQ(p1->refcount(), 1);
    EXPECT_EQ(destroyed, 0);
}

TEST(IntrusivePtr, MoveDoesNotChangeRefCount) {
    int destroyed = 0;
    auto p1 = avf::make_intrusive<Counted>(&destroyed);
    EXPECT_EQ(p1->refcount(), 1);

    auto p2 = std::move(p1);
    EXPECT_EQ(p1.get(), nullptr);
    EXPECT_EQ(p2->refcount(), 1);
}

TEST(IntrusivePtr, ResetReleasesRef) {
    int destroyed = 0;
    auto p = avf::make_intrusive<Counted>(&destroyed);
    EXPECT_EQ(destroyed, 0);
    p.reset();
    EXPECT_EQ(destroyed, 1);
    EXPECT_EQ(p.get(), nullptr);
}

TEST(IntrusivePtr, IsWritableOnlyWhenUnique) {
    int destroyed = 0;
    auto p1 = avf::make_intrusive<Counted>(&destroyed);
    EXPECT_TRUE(p1->is_writable());
    auto p2 = p1;
    EXPECT_FALSE(p1->is_writable());
    p2.reset();
    EXPECT_TRUE(p1->is_writable());
}
