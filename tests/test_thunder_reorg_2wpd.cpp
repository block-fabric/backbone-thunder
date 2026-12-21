// The 2WPD window a disconnected block undoes (thunder-rust 3c26d98, v0.19.3: "disconnect 2WPD from the parent's
// prev_main_hash, as `connect` does"). The old window started after the newest deposit or withdrawal-bundle-event row
// applied below the tip, and when both rows were applied by the same block it picked the bundle event's mainchain
// block, the earlier one. Disconnecting a child of a block whose window held a bundle event and then a later deposit
// undid that deposit a second time: State::disconnect_2wpd threw "assert deposit block" (their node panicked), the
// reorg never committed and the node stayed on its old tip. The window is now (parent.prev_main_hash,
// tip.prev_main_hash], all ancestors at genesis, under both rule sets. Driven through the node's own mainchain
// handling (Node::sync_to_mainchain_tip) on an in-memory store, as upstream's reorg_across_peg_history trial is
// through two nodes.
#include "test.h"

#include <thunder/node.h>

using namespace thunder;
using bt::kv::Txn;

namespace {

Hash32 M(uint32_t height, uint8_t branch = 0)
{
    Hash32 h;
    h[0] = uint8_t(height);
    h[1] = uint8_t(height >> 8);
    h[2] = branch;
    h[31] = 0x2d;
    return h;
}

struct PegLab {
    Node node;
    std::map<Hash32, Header> side;

    explicit PegLab(Rules r) : node(config(r)) { node.attach_store(std::make_unique<bt::kv::MemStore>()); }
    static NodeConfig config(Rules r)
    {
        NodeConfig c;
        c.rules = r;
        return c;
    }

    void main(const Hash32& h, const std::optional<Hash32>& prev, std::optional<Hash32> commitment = std::nullopt,
              std::vector<bt::mainchain::BlockEvent> events = {})
    {
        Txn t(node.store());
        bt::mainchain::BlockHeaderInfo hi;
        hi.block_hash = h;
        hi.prev_block_hash = prev ? *prev : Hash32{};
        hi.height = prev ? node.archive().need_main(t, *prev).height + 1 : 0;
        hi.work[0] = 1;
        node.archive().put_main_header_info(t, hi);
        bt::mainchain::BlockInfo bi;
        bi.bmm_commitment = commitment;
        bi.events = std::move(events);
        node.archive().put_main_block_info(t, h, bi);
        t.commit();
    }

    /** The mainchain blocks a block connects (reorg_to_tip's batch): after its parent's prev_main, up to its own. */
    bt::mainchain::TwoWayPegData window(const Txn& t, const Hash32& prev_main, const std::optional<Hash32>& parent)
    {
        std::optional<Hash32> stop;
        if (parent) stop = side.at(*parent).prev_main_hash;
        std::vector<Hash32> anc;
        for (Hash32 cur = prev_main; !cur.is_zero() && cur != stop; cur = node.archive().need_main(t, cur).prev)
            anc.push_back(cur);
        bt::mainchain::TwoWayPegData d;
        for (auto it = anc.rbegin(); it != anc.rend(); ++it) d.block_info.emplace_back(*it, node.archive().main_block_info(t, *it));
        return d;
    }

    /** An empty sidechain block on the node's current tip, its roots those the node would compute; received, not
     *  connected. */
    Header make(const Hash32& prev_main)
    {
        Header h;
        std::optional<Hash32> parent = node.tip();
        h.prev_side_hash = parent;
        h.prev_main_hash = prev_main;
        Body b;
        h.merkle_root = node.state().v019() ? *compute_merkle_root(b.coinbase, {}, b.authorizations) : *compute_merkle_root(b.coinbase, {});
        Txn t(node.store());
        auto& st = node.state();
        PrevalidatedBlock pre;
        if (st.v019()) {
            auto d = window(t, prev_main, parent);
            std::vector<uint32_t> heights;
            for (auto& [m, _] : d.block_info) heights.push_back(node.archive().need_main(t, m).height);
            st.connect_2wpd(t, d, heights);
            pre = st.prevalidate(t, h, b, node.archive().need_main(t, prev_main).height, State::CheckOpts{true, false});
        } else {
            pre = st.prevalidate(t, h, b, State::CheckOpts{true, false});
        }
        t.abort();
        h.roots = pre.roots_after;
        return h;
    }
    Hash32 receive(const Header& h)
    {
        node.receive_block(h, Body{});
        side[h.hash()] = h;
        return h.hash();
    }
    /** A block on another parent with the roots of `like` (same accumulator: empty blocks, no 2WPD events between). */
    Hash32 sibling(const Header& like, const Hash32& parent, const Hash32& prev_main)
    {
        Header h = like;
        h.prev_side_hash = parent;
        h.prev_main_hash = prev_main;
        return receive(h);
    }
    bool sync(const Hash32& tip) { return node.sync_to_mainchain_tip(tip); }
};

const Hash32 M6ID = [] {
    Hash32 h;
    h[0] = 0x66;
    h[31] = 0x6d;
    return h;
}();

bt::mainchain::Deposit deposit(const Address& a, uint64_t value)
{
    bt::mainchain::Deposit d;
    d.txid[0] = 0xd1;
    d.txid[31] = 0x5d;
    std::string s = a.to_base58();
    d.address.assign(s.begin(), s.end());
    d.value_sats = value;
    return d;
}

/** S0 (genesis); S1 whose window holds a bundle event (M3) and then a deposit (M4); S2 on it, applying nothing.
 *  Returns S0, S1, S2. */
struct PegChain {
    Hash32 s0, s1, s2;
    Header empty_after_s1; // S2's header: the roots any empty block on S1 has
    Address to;
    uint64_t value = 21'000'000;
};

PegChain build(PegLab& l)
{
    PegChain c;
    c.to.b[0] = 0xa7;
    l.main(M(0), std::nullopt);
    l.main(M(1), M(0));
    c.s0 = l.receive(l.make(M(1)));
    l.main(M(2), M(1), c.s0);
    CHECK(l.sync(M(2)));
    CHECK(l.node.tip() == c.s0);
    bt::mainchain::WithdrawalBundleEvent we;
    we.m6id = M6ID;
    we.status = bt::mainchain::BundleStatus::Submitted;
    l.main(M(3), M(2), std::nullopt, {we});
    l.main(M(4), M(3), std::nullopt, {deposit(c.to, c.value)});
    c.s1 = l.receive(l.make(M(4)));
    l.main(M(5), M(4), c.s1);
    CHECK(l.sync(M(5)));
    CHECK(l.node.tip() == c.s1);
    c.empty_after_s1 = l.make(M(5));
    c.s2 = l.receive(c.empty_after_s1);
    l.main(M(6), M(5), c.s2);
    CHECK(l.sync(M(6)));
    CHECK(l.node.tip() == c.s2);
    CHECK_EQ(*l.node.height(), 2u);
    return c;
}

/** The node's state after the reorg holds S1's peg history exactly once. */
void check_peg_history(PegLab& l, const PegChain& c)
{
    bool found = false;
    for (auto& [op, o] : l.node.utxos())
        if (o.address == c.to) found = o.get_value() == c.value;
    CHECK(found);
    CHECK_EQ(l.node.sidechain_wealth(), c.value);
    auto b = l.node.withdrawal_bundle(M6ID);
    CHECK(b && b->second == BundleStatus::Submitted);
}

void reorg_across_peg_history(Rules r)
{
    PegLab l(r);
    PegChain c = build(l);
    // a better branch from S1: S2', S3'; adopting it disconnects S2, whose parent S1 applied the bundle event at M3
    // and the later deposit at M4
    Hash32 s2b = l.sibling(c.empty_after_s1, c.s1, M(6));
    l.main(M(7), M(6), s2b);
    Hash32 s3b = l.sibling(c.empty_after_s1, s2b, M(7));
    l.main(M(8), M(7), s3b);
    CHECK(l.sync(M(8)));
    CHECK(l.node.tip() == s3b); // before 3c26d98: "assert deposit block", the node stayed on S2
    CHECK_EQ(*l.node.height(), 3u);
    check_peg_history(l, c);
}

void invalidate_across_peg_history(Rules r)
{
    PegLab l(r);
    PegChain c = build(l);
    bool threw = false;
    try {
        l.node.invalidate_block(c.s2);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "  invalidate_block: %s\n", e.what());
        threw = true;
    }
    CHECK(!threw);
    CHECK(l.node.tip() == c.s1);
    CHECK_EQ(*l.node.height(), 1u);
    check_peg_history(l, c);
    // and on down to genesis: S1's window, all of it, is undone once
    l.node.invalidate_block(c.s1);
    CHECK(l.node.tip() == c.s0);
    CHECK(l.node.utxos().empty());
    CHECK_EQ(l.node.sidechain_wealth(), 0u);
    CHECK(!l.node.withdrawal_bundle(M6ID));
}

} // namespace

TEST(reorg_across_peg_history_v019) { reorg_across_peg_history(Rules::V0_19); }
TEST(reorg_across_peg_history_v018) { reorg_across_peg_history(Rules::V0_18); }
TEST(invalidate_across_peg_history_v019) { invalidate_across_peg_history(Rules::V0_19); }
TEST(invalidate_across_peg_history_v018) { invalidate_across_peg_history(Rules::V0_18); }
