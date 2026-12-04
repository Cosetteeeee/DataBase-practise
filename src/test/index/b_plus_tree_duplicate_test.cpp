// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

/**
 * @file b_plus_tree_duplicate_test.cpp
 * @brief 第 8 次实验课「Lab2 任务 2（插入）+ 任务 3（删除）」的补充验收测试：
 *        非唯一索引的重复键（同一 key 多条记录）专项，共 8 个测试点、15 分。
 *
 * 为什么需要这个文件：官方 b_plus_tree_insert_test.cpp 的重复 key 用例只覆盖
 * "同一个叶子里并存两条相同 key"，官方 b_plus_tree_delete_test.cpp 的大规模用例
 * 又刻意避免重复 key。实验7 的 lookup_only_test.cpp 也只测了单叶内的重复 key。
 * 当叶子分裂把同一 key 切到多个叶子（文档"key=7 分布在两个叶子"的例子）时，
 * get_value / 树层 lower_bound / upper_bound / IndexScan / delete_entry 都要跨叶处理，
 * 这些路径此前没有任何测试覆盖。
 *
 * 8 个测试点及分值（与实验提示一致）：
 *   NonUniqueKeepsDuplicatesInOneLeaf        2 分  非唯一索引：单叶内并存多条同 key
 *   NonUniqueDeleteRemovesOnlyMatchingRid    3 分  删除必须同时匹配 (key, rid)
 *   DuplicatesSpanManyLeaves                 3 分  同一 key 跨多个叶子：取全/区间/扫描
 *   DeleteDuplicatesAcrossLeaves             2 分  跨叶子删除重复键（含向前驱叶回溯）
 *   RandomizedDuplicateWorkload              2 分  随机插删重复键，对照 multimap 全量校验
 *   UniqueIndexRejectsDuplicateKeys          1 分  唯一索引拒绝重复 key（抛异常）
 *   UniqueRejectionLeavesTreeUnchanged       1 分  被拒绝的插入不得改动树
 *   UniqueAllowsReinsertAfterDelete          1 分  唯一索引删除后允许重新插入
 *
 * 使用方式见同目录 README-实验8补充测试代码-接入说明.md。
 */

#include <unistd.h>  // for chdir, system

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "gtest/gtest.h"

#define private public
#include "index/b_plus_tree.h"
#undef private  // 测试需要调整 tree_order、检查文件头。

#include "b_plus_tree_invariant_checker.h"
#include "common/errors.h"
#include "index/index_manager.h"
#include "index/index_scan.h"
#include "record/rm.h"
#include "storage/buffer_pool_manager.h"
#include "system/sm.h"
#include "transaction/transaction.h"

const std::string TEST_DB_NAME = "BPlusTreeDuplicateTest_db";  // 以数据库名作为根目录
const std::string TEST_FILE_NAME = "table1";                   // 测试文件名的前缀
const std::vector<std::string> TEST_COL = {"col1"};
const std::vector<ColMeta> TEST_COL_META = {
    {.tab_name = TEST_FILE_NAME, .name = "col1", .type = TYPE_INT, .len = sizeof(int), .offset = 0, .index = true}};

/** 测试用小阶数：max_size = 4，重复 key 很快就会被分裂到不同叶子。 */
constexpr int kTestTreeOrder = 3;

/**
 * DeleteDuplicatesAcrossLeaves 用的固定序列（14 条，key=7 共 6 条）：
 * 先插入 5,7,7,7,9 让根叶分裂出 [7,7] 与 [7,9]，再继续插入与 7 交错的键，
 * 最终 key=7 分布在左右两个叶子里，中间隔着若干次分裂与合并。
 */
const std::vector<int64_t> kSeedKeys = {5, 7, 7, 7, 9, 2, 4, 6, 8, 7, 7, 7, 1, 3};

/** kSeedKeys 中 key=7 的插入下标。 */
const std::vector<size_t> kSeedSevenIndexes = {1, 2, 3, 9, 10, 11};

/**
 * DuplicatesSpanManyLeaves 用的固定序列（15 条，key=7 共 12 条）：
 * 三条 7 后插一个小键，再插三条 7，再插一个小键……迫使 7 被分裂到多个叶子。
 */
const std::vector<int64_t> kSpanKeys = {7, 7, 7, 1, 7, 7, 7, 2, 7, 7, 7, 3, 7, 7, 7};

/** 第 i 次插入使用的 Rid：与插入序号一一对应，便于核对顺序。 */
Rid rid_of(int64_t key, size_t i) {
    (void)key;
    return {.page_no = static_cast<int32_t>(100 + i), .slot_no = static_cast<int32_t>(i)};
}

class BPlusTreeDuplicateTests : public ::testing::Test {
public:
    std::unique_ptr<DiskManager> disk_manager_;
    std::unique_ptr<BufferPoolManager> buffer_pool_manager_;
    std::unique_ptr<IndexManager> index_manager_;
    std::unique_ptr<BPlusTree> tree_;
    std::unique_ptr<Transaction> txn_;
    std::unique_ptr<RmManager> rm_;
    std::unique_ptr<SmManager> sm_;
    PinSnapshot pin_baseline_;

    void SetUp() override {
        ::testing::Test::SetUp();
        disk_manager_ = std::make_unique<DiskManager>();
        buffer_pool_manager_ = std::make_unique<BufferPoolManager>(200, disk_manager_.get());
        index_manager_ = std::make_unique<IndexManager>(disk_manager_.get(), buffer_pool_manager_.get());
        txn_ = std::make_unique<Transaction>(0);
        rm_ = std::make_unique<RmManager>(disk_manager_.get(), buffer_pool_manager_.get());
        sm_ = std::make_unique<SmManager>(disk_manager_.get(), buffer_pool_manager_.get(), rm_.get(),
                                          index_manager_.get());

        if (disk_manager_->is_dir(TEST_DB_NAME)) {
            std::string cmd = "rm -rf " + TEST_DB_NAME;
            if (system(cmd.c_str()) < 0) {
                throw UnixError();
            }
        }
        sm_->create_db(TEST_DB_NAME);
        assert(disk_manager_->is_dir(TEST_DB_NAME));
        if (chdir(TEST_DB_NAME.c_str()) < 0) {
            throw UnixError();
        }
        if (index_manager_->exists(TEST_FILE_NAME, TEST_COL)) {
            index_manager_->destroy_index(TEST_FILE_NAME, TEST_COL);
        }
        std::vector<ColDef> coldef;
        coldef.push_back({.name = "col1", .type = TYPE_INT, .len = 4});
        coldef.push_back({.name = "col2", .type = TYPE_INT, .len = 4});
        sm_->create_table(TEST_FILE_NAME, coldef, nullptr);
        index_manager_->create_index(IndexMeta::make(TEST_FILE_NAME, TEST_COL_META));
        tree_ = index_manager_->open_index(TEST_FILE_NAME, TEST_COL);
        assert(tree_ != nullptr);
        apply_small_order();
        pin_baseline_ = buffer_pool_manager_->get_pin_snapshot();
    }

    void TearDown() override {
        EXPECT_EQ(buffer_pool_manager_->get_pin_snapshot(), pin_baseline_) << "buffer pool pin state changed";
        index_manager_->close_index(tree_.get());
        if (chdir("..") < 0) {
            throw UnixError();
        }
        assert(disk_manager_->is_dir(TEST_DB_NAME));
    }

    /** 重建索引（UniqueIndex... 用例需要唯一索引），并保持小阶数。 */
    void RecreateIndex(bool unique) {
        index_manager_->close_index(tree_.get());
        tree_.reset();
        index_manager_->destroy_index(TEST_FILE_NAME, TEST_COL);
        index_manager_->create_index(IndexMeta::make(TEST_FILE_NAME, TEST_COL_META, unique));
        tree_ = index_manager_->open_index(TEST_FILE_NAME, TEST_COL);
        apply_small_order();
        pin_baseline_ = buffer_pool_manager_->get_pin_snapshot();
    }

    ::testing::AssertionResult tree_invariants_hold() const {
        const auto report = BPlusTreeInvariantChecker::check(*tree_);
        if (report.ok()) return ::testing::AssertionSuccess();
        return ::testing::AssertionFailure() << report.describe();
    }

    /** 按给定顺序插入 keys；rid 按插入序号生成，键值对为 (key_i, rid_i)。 */
    void insert_all(const std::vector<int64_t>& keys) {
        for (size_t i = 0; i < keys.size(); ++i) {
            const int64_t key = keys[i];
            const Rid rid = rid_of(key, i);
            ASSERT_NE(tree_->insert_entry(reinterpret_cast<const char*>(&key), rid, txn_.get()),
                      static_cast<page_id_t>(-1));
            SCOPED_TRACE("after inserting key " + std::to_string(key));
            ASSERT_TRUE(tree_invariants_hold());
        }
    }

    /** 全树扫描出的 Rid 序列（叶子链顺序 = key 有序 + 同 key 按插入序）。 */
    std::vector<Rid> collect_scan_rids() const {
        std::vector<Rid> out;
        IndexScan scan(tree_.get(), tree_->leaf_begin(), tree_->leaf_end());
        while (!scan.is_end()) {
            out.push_back(scan.rid());
            scan.next();
        }
        return out;
    }

    /** 全树扫描：结果应与 mock（key → Rid 的有序表）完全一致。 */
    void full_scan_matches(const std::multimap<int64_t, Rid>& mock) {
        IndexScan scan(tree_.get(), tree_->leaf_begin(), tree_->leaf_end());
        auto it = mock.begin();
        while (!scan.is_end() && it != mock.end()) {
            EXPECT_EQ(scan.rid(), it->second);
            ++it;
            scan.next();
        }
        EXPECT_TRUE(scan.is_end());
        EXPECT_EQ(it, mock.end());
    }

    /** 断言 get_value(key) 返回的 Rid 与 expected 完全一致（数量 + 顺序）。 */
    void expect_value_equals(const int64_t key, const std::vector<Rid>& expected) {
        std::vector<Rid> rids;
        const bool found = tree_->get_value(reinterpret_cast<const char*>(&key), &rids, txn_.get());
        if (expected.empty()) {
            EXPECT_FALSE(found) << "key " << key << " should be absent";
            return;
        }
        ASSERT_TRUE(found) << "key " << key << " should exist";
        ASSERT_EQ(rids.size(), expected.size()) << "rid count mismatch for key " << key;
        for (size_t i = 0; i < rids.size(); ++i) {
            EXPECT_EQ(rids[i], expected[i]) << "rid out of order at index " << i << " for key " << key;
        }
    }

private:
    void apply_small_order() {
        assert(kTestTreeOrder > 2 && kTestTreeOrder <= tree_->file_header_->tree_order_);
        tree_->file_header_->tree_order_ = kTestTreeOrder;
    }
};

/**
 * @brief 非唯一索引（默认）：同一 key 的多条记录可以在同一个叶子里并存，取回时按插入顺序。
 *
 * @note lab2 补充验收 计分：2 points
 */
TEST_F(BPlusTreeDuplicateTests, NonUniqueKeepsDuplicatesInOneLeaf) {
    ASSERT_FALSE(tree_->is_unique());

    const int64_t seven = 7;
    const std::vector<Rid> three = {Rid{.page_no = 100, .slot_no = 0},
                                    Rid{.page_no = 101, .slot_no = 1},
                                    Rid{.page_no = 102, .slot_no = 2}};
    for (const Rid& rid : three) {
        ASSERT_NE(tree_->insert_entry(reinterpret_cast<const char*>(&seven), rid, txn_.get()),
                  static_cast<page_id_t>(-1));
        ASSERT_TRUE(tree_invariants_hold());
    }

    // 三条 (7, rid) 都放进初始根叶：没有分裂，页数仍是初始的 3（文件头 + 哨兵 + 根叶）。
    EXPECT_EQ(tree_->file_header_->page_count_, INDEX_INITIAL_PAGE_COUNT);
    EXPECT_EQ(tree_->file_header_->root_page_, INDEX_INITIAL_ROOT_PAGE);
    IndexNode root = tree_->fetch_node(INDEX_INITIAL_ROOT_PAGE);
    ASSERT_TRUE(root.valid());
    EXPECT_TRUE(root->is_leaf_page());
    EXPECT_EQ(root->get_size(), 3);

    // get_value 按插入顺序取回全部三条；区间端点均在本叶内。
    expect_value_equals(seven, three);
    const IndexPosition lower = tree_->lower_bound(reinterpret_cast<const char*>(&seven));
    const IndexPosition upper = tree_->upper_bound(reinterpret_cast<const char*>(&seven));
    EXPECT_EQ(lower, tree_->leaf_begin());
    EXPECT_EQ(upper, tree_->leaf_end());

    std::multimap<int64_t, Rid> mock;
    mock.emplace(seven, three[0]);
    mock.emplace(seven, three[1]);
    mock.emplace(seven, three[2]);
    full_scan_matches(mock);
}

/**
 * @brief 删除必须同时匹配 (key, rid)：rid 不匹配时不动树；匹配时只删掉那一条。
 *
 * @note lab2 补充验收 计分：3 points
 */
TEST_F(BPlusTreeDuplicateTests, NonUniqueDeleteRemovesOnlyMatchingRid) {
    const int64_t seven = 7;
    const char* seven_key = reinterpret_cast<const char*>(&seven);
    const std::vector<Rid> three = {Rid{.page_no = 100, .slot_no = 0},
                                    Rid{.page_no = 101, .slot_no = 1},
                                    Rid{.page_no = 102, .slot_no = 2}};
    for (const Rid& rid : three) {
        ASSERT_NE(tree_->insert_entry(seven_key, rid, txn_.get()), static_cast<page_id_t>(-1));
    }
    ASSERT_TRUE(tree_invariants_hold());

    // (1) key 存在但 rid 不匹配：删除失败，三条记录原样保留。
    const Rid missing{.page_no = 999, .slot_no = 999};
    EXPECT_FALSE(tree_->delete_entry(seven_key, missing, txn_.get()));
    ASSERT_TRUE(tree_invariants_hold());
    expect_value_equals(seven, three);

    // (2) 逐条删除：每次只少一条，剩下的保持插入顺序。
    EXPECT_TRUE(tree_->delete_entry(seven_key, three[1], txn_.get()));
    ASSERT_TRUE(tree_invariants_hold());
    expect_value_equals(seven, {three[0], three[2]});

    EXPECT_TRUE(tree_->delete_entry(seven_key, three[0], txn_.get()));
    ASSERT_TRUE(tree_invariants_hold());
    expect_value_equals(seven, {three[2]});

    // (3) 最后一条删掉后，key 彻底不存在，树回到空叶状态。
    EXPECT_TRUE(tree_->delete_entry(seven_key, three[2], txn_.get()));
    ASSERT_TRUE(tree_invariants_hold());
    expect_value_equals(seven, {});
    EXPECT_EQ(tree_->leaf_begin(), tree_->leaf_end());
    EXPECT_TRUE(collect_scan_rids().empty());
}

/**
 * @brief 同一 key 被分裂到多个叶子：get_value 取全、lower/upper 端点跨叶、区间扫描不重不漏。
 *
 * @note lab2 补充验收 计分：3 points
 */
TEST_F(BPlusTreeDuplicateTests, DuplicatesSpanManyLeaves) {
    insert_all(kSpanKeys);  // 12 条 key=7，穿插 1/2/3，迫使 7 分布到多个叶子
    ASSERT_TRUE(tree_invariants_hold());

    // 12 条 7 的 Rid（按插入顺序）：插入下标 0,1,2,4,5,6,8,9,10,12,13,14。
    std::vector<Rid> expected_seven;
    for (size_t i = 0; i < kSpanKeys.size(); ++i) {
        if (kSpanKeys[i] == 7) {
            expected_seven.push_back(rid_of(kSpanKeys[i], i));
        }
    }
    ASSERT_EQ(expected_seven.size(), 12u);

    // (1) get_value 跨叶子取回全部 12 条，顺序与插入顺序一致。
    const int64_t seven = 7;
    expect_value_equals(seven, expected_seven);

    // (2) 区间端点：lower 落在第一个 7；所有 key 都 <= 7，upper 应为 leaf_end()。
    const IndexPosition lower = tree_->lower_bound(reinterpret_cast<const char*>(&seven));
    const IndexPosition upper = tree_->upper_bound(reinterpret_cast<const char*>(&seven));
    EXPECT_EQ(tree_->get_rid(lower), expected_seven.front());
    EXPECT_EQ(upper, tree_->leaf_end());

    // (3) [lower, leaf_end) 区间扫出 12 条，且分布在不小于 3 个叶子上。
    std::set<page_id_t> pages;
    IndexScan scan(tree_.get(), lower, upper);
    size_t count = 0;
    while (!scan.is_end()) {
        EXPECT_EQ(scan.rid(), expected_seven[count]);
        pages.insert(scan.position().page_no);
        ++count;
        scan.next();
    }
    EXPECT_EQ(count, expected_seven.size());
    EXPECT_GE(pages.size(), 3u) << "duplicates should span at least three leaves";

    // (4) 全树扫描与 multimap 的有序结果一致。
    std::multimap<int64_t, Rid> mock;
    for (size_t i = 0; i < kSpanKeys.size(); ++i) {
        mock.emplace(kSpanKeys[i], rid_of(kSpanKeys[i], i));
    }
    full_scan_matches(mock);
}

/**
 * @brief 跨叶子删除重复键：既要从路由叶子向前驱叶回溯，也要就地删除；
 *        删除引发的合并/重分配不得破坏剩余重复键与全树结构；最后清空整棵树。
 *
 * @note lab2 补充验收 计分：2 points
 */
TEST_F(BPlusTreeDuplicateTests, DeleteDuplicatesAcrossLeaves) {
    insert_all(kSeedKeys);
    const int64_t seven = 7;
    const char* seven_key = reinterpret_cast<const char*>(&seven);
    std::vector<Rid> all_seven;
    for (const size_t idx : kSeedSevenIndexes) {
        all_seven.push_back(rid_of(kSeedKeys[idx], idx));
    }

    // (1) 删除不存在的 (key, rid)：返回 false，树保持原样。
    const Rid missing{.page_no = 999, .slot_no = 999};
    EXPECT_FALSE(tree_->delete_entry(seven_key, missing, txn_.get()));
    ASSERT_TRUE(tree_invariants_hold());
    expect_value_equals(seven, all_seven);

    // (2) 逐条删除 6 个 7。第一条在路由叶子的左侧，必须靠向前回溯才能找到；
    //     其余各条交替就地删除，删除过程会触发叶子合并与内部结点重分配。
    const std::vector<size_t> delete_order = {0, 5, 1, 2, 3, 4};
    std::vector<Rid> remaining = all_seven;
    for (const size_t idx : delete_order) {
        SCOPED_TRACE("deleting duplicate rid (page " + std::to_string(all_seven[idx].page_no) + ", slot " +
                     std::to_string(all_seven[idx].slot_no) + ")");
        remaining.erase(std::remove(remaining.begin(), remaining.end(), all_seven[idx]), remaining.end());
        EXPECT_TRUE(tree_->delete_entry(seven_key, all_seven[idx], txn_.get())) << "delete should succeed";
        ASSERT_TRUE(tree_invariants_hold());
        expect_value_equals(seven, remaining);
    }

    // (3) 6 个 7 全部删除后，全树扫描与剩余 8 条的有序结果一致。
    std::multimap<int64_t, Rid> mock;
    for (size_t i = 0; i < kSeedKeys.size(); ++i) {
        mock.emplace(kSeedKeys[i], rid_of(kSeedKeys[i], i));
    }
    for (const size_t idx : kSeedSevenIndexes) {
        mock.erase(mock.find(kSeedKeys[idx]));
    }
    ASSERT_EQ(mock.size(), 8u);
    full_scan_matches(mock);

    // (4) 继续删除全部剩余键：树被清空后仍保持结构一致。
    for (auto it = mock.begin(); it != mock.end();) {
        const int64_t key = it->first;
        const Rid rid = it->second;
        SCOPED_TRACE("emptying tree, deleting key " + std::to_string(key));
        EXPECT_TRUE(tree_->delete_entry(reinterpret_cast<const char*>(&key), rid, txn_.get()));
        ASSERT_TRUE(tree_invariants_hold());
        it = mock.erase(it);
    }
    EXPECT_TRUE(mock.empty());
    expect_value_equals(seven, {});
    EXPECT_EQ(tree_->leaf_begin(), tree_->leaf_end());
    EXPECT_TRUE(collect_scan_rids().empty());
    ASSERT_TRUE(tree_invariants_hold());
}

/**
 * @brief 随机插删重复键（固定种子，可复现）：每一步都做结构校验，
 *        结束后全树扫描与 get_value 的顺序、数量都和 std::multimap 基准完全一致。
 *
 * @note lab2 补充验收 计分：2 points
 */
TEST_F(BPlusTreeDuplicateTests, RandomizedDuplicateWorkload) {
    std::mt19937 rng(20260318u);  // 固定种子：失败可复现
    const int kKeySpace = 50;     // 小键空间 → 大量重复 key
    const int kOps = 600;
    const size_t kSoftCap = 80;   // 键值对数量软上限，控制插入/删除比例

    std::multimap<int64_t, Rid> mock;
    int32_t rid_counter = 0;
    int ops = 0;
    while (ops < kOps) {
        const bool do_insert = mock.size() <= 1 || mock.size() >= kSoftCap
                                   ? mock.size() <= 1
                                   : std::uniform_real_distribution<>(0.0, 1.0)(rng) <
                                         1.0 - static_cast<double>(mock.size()) / kSoftCap;
        if (do_insert) {
            const int64_t key = std::uniform_int_distribution<int>(0, kKeySpace - 1)(rng);
            const Rid rid{.page_no = rid_counter, .slot_no = rid_counter};
            ++rid_counter;
            ASSERT_NE(tree_->insert_entry(reinterpret_cast<const char*>(&key), rid, txn_.get()),
                      static_cast<page_id_t>(-1));
            mock.emplace(key, rid);
        } else {
            // 从基准中随机挑一条 (key, rid) 精确删除。
            const size_t idx = std::uniform_int_distribution<size_t>(0, mock.size() - 1)(rng);
            auto it = mock.begin();
            std::advance(it, idx);
            const int64_t key = it->first;
            const Rid rid = it->second;
            ASSERT_TRUE(tree_->delete_entry(reinterpret_cast<const char*>(&key), rid, txn_.get()));
            mock.erase(it);
        }
        ++ops;
        if (ops % 64 == 0) {
            SCOPED_TRACE("after randomized operation " + std::to_string(ops));
            ASSERT_TRUE(tree_invariants_hold());
        }
    }
    ASSERT_TRUE(tree_invariants_hold());

    // (1) 全树扫描与基准完全一致（含同 key 的插入顺序）。
    full_scan_matches(mock);

    // (2) 每个 key 的 get_value 数量与顺序都和基准一致。
    for (auto it = mock.begin(); it != mock.end();) {
        const int64_t key = it->first;
        const auto range = mock.equal_range(key);
        std::vector<Rid> expected;
        for (auto r = range.first; r != range.second; ++r) {
            expected.push_back(r->second);
        }
        expect_value_equals(key, expected);
        it = range.second;
    }
}

/**
 * @brief 唯一索引拒绝重复 key：第二次插入同一 key 抛 DuplicateKeyError。
 *
 * @note lab2 补充验收 计分：1 point
 */
TEST_F(BPlusTreeDuplicateTests, UniqueIndexRejectsDuplicateKeys) {
    RecreateIndex(true);
    ASSERT_TRUE(tree_->is_unique());

    const int64_t seven = 7;
    const char* seven_key = reinterpret_cast<const char*>(&seven);
    const Rid first{.page_no = 1, .slot_no = 0};
    const Rid second{.page_no = 1, .slot_no = 1};
    ASSERT_NE(tree_->insert_entry(seven_key, first, txn_.get()), static_cast<page_id_t>(-1));
    EXPECT_THROW(tree_->insert_entry(seven_key, second, txn_.get()), DuplicateKeyError);

    expect_value_equals(seven, {first});
    ASSERT_TRUE(tree_invariants_hold());
}

/**
 * @brief 被唯一约束拒绝的插入不得对树做任何修改：页数、根、叶子端点、扫描结果全部不变。
 *
 * @note lab2 补充验收 计分：1 point
 */
TEST_F(BPlusTreeDuplicateTests, UniqueRejectionLeavesTreeUnchanged) {
    RecreateIndex(true);
    const std::vector<int64_t> keys = {5, 7, 9};
    for (const int64_t key : keys) {
        const Rid rid{.page_no = static_cast<int32_t>(key), .slot_no = 0};
        ASSERT_NE(tree_->insert_entry(reinterpret_cast<const char*>(&key), rid, txn_.get()),
                  static_cast<page_id_t>(-1));
    }
    ASSERT_TRUE(tree_invariants_hold());

    // 记录被拒绝插入之前的全部状态。
    const int page_count = tree_->file_header_->page_count_;
    const page_id_t root_page = tree_->file_header_->root_page_;
    const page_id_t first_leaf = tree_->file_header_->first_leaf_;
    const page_id_t last_leaf = tree_->file_header_->last_leaf_;
    const std::vector<Rid> scan_before = collect_scan_rids();
    const int64_t seven = 7;
    std::vector<Rid> value_before;
    ASSERT_TRUE(tree_->get_value(reinterpret_cast<const char*>(&seven), &value_before, txn_.get()));

    // 重复插入被拒绝。
    const Rid dup{.page_no = 1, .slot_no = 1};
    EXPECT_THROW(tree_->insert_entry(reinterpret_cast<const char*>(&seven), dup, txn_.get()), DuplicateKeyError);

    // 树的所有可见状态与被拒绝前完全一致。
    EXPECT_EQ(tree_->file_header_->page_count_, page_count);
    EXPECT_EQ(tree_->file_header_->root_page_, root_page);
    EXPECT_EQ(tree_->file_header_->first_leaf_, first_leaf);
    EXPECT_EQ(tree_->file_header_->last_leaf_, last_leaf);
    EXPECT_EQ(collect_scan_rids(), scan_before);
    expect_value_equals(seven, value_before);
    ASSERT_TRUE(tree_invariants_hold());
}

/**
 * @brief 唯一索引删除某 key 后，允许重新插入该 key；再删再插依然成立。
 *
 * @note lab2 补充验收 计分：1 point
 */
TEST_F(BPlusTreeDuplicateTests, UniqueAllowsReinsertAfterDelete) {
    RecreateIndex(true);
    const int64_t seven = 7;
    const char* seven_key = reinterpret_cast<const char*>(&seven);

    const Rid first{.page_no = 1, .slot_no = 0};
    ASSERT_NE(tree_->insert_entry(seven_key, first, txn_.get()), static_cast<page_id_t>(-1));

    // 删除后 key 不存在，此时重新插入不应再抛 DuplicateKeyError。
    EXPECT_TRUE(tree_->delete_entry(seven_key, first, txn_.get()));
    expect_value_equals(seven, {});
    const Rid reinserted{.page_no = 2, .slot_no = 0};
    EXPECT_NO_THROW(tree_->insert_entry(seven_key, reinserted, txn_.get()));
    expect_value_equals(seven, {reinserted});
    ASSERT_TRUE(tree_invariants_hold());

    // 再删再插一轮，确认约束只作用于"当前存在"的 key。
    EXPECT_TRUE(tree_->delete_entry(seven_key, reinserted, txn_.get()));
    const Rid third{.page_no = 3, .slot_no = 0};
    EXPECT_NO_THROW(tree_->insert_entry(seven_key, third, txn_.get()));
    expect_value_equals(seven, {third});
    ASSERT_TRUE(tree_invariants_hold());
}
