// CosmicCuddle - DEV-01, checkpoint 169. Isolated review fixture only.
// Exact combined Core 527175e6a95668fe18000e3592c0c0606a7aec53.
// No DB connection, writer registration, receipt, execution or runtime ABI.
// A real caller must supply the existing coordinator's original fence, ordered
// reservation, immutable quote, positive acknowledgement, independent proof,
// and owner-context reconciliation. This helper proves none of those.
#include <cassert>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>

namespace RepairReview
{
    struct Image
    {
        std::uint32_t owner, account, item, entry, money, cost;
        std::uint16_t durability, maximum;
        std::uint8_t slot; // first fixture: equipped, persisted bag=0
    };

    bool Valid(Image const& x)
    {
        return x.owner && x.account && x.item && x.entry && x.slot < 19 &&
            x.cost && x.cost <= x.money && x.durability < x.maximum;
    }

    // The same image must be supplied by the exact attached owner and read
    // independently from persisted rows. These numeric-only fragments are for
    // review of the eventual guarded transaction; they are not authorization.
    std::optional<std::string> ExactRows(Image const& x, bool after)
    {
        if (!Valid(x)) return std::nullopt;
        auto n=[](auto v){ return std::to_string(v); };
        return "EXISTS (SELECT 1 FROM characters WHERE guid="+n(x.owner)+
            " AND account="+n(x.account)+" AND deleteDate IS NULL AND money="+
            n(after ? x.money-x.cost : x.money)+") AND EXISTS (SELECT 1 FROM item_instance i"
            " JOIN character_inventory v ON v.item=i.guid WHERE i.guid="+n(x.item)+
            " AND i.owner_guid="+n(x.owner)+" AND i.itemEntry="+n(x.entry)+
            " AND i.durability="+n(after ? x.maximum : x.durability)+
            " AND v.guid="+n(x.owner)+" AND v.bag=0 AND v.slot="+n(x.slot)+
            ") AND NOT EXISTS (SELECT 1 FROM mail_items WHERE item_guid="+n(x.item)+
            ") AND NOT EXISTS (SELECT 1 FROM auctionhouse WHERE itemguid="+n(x.item)+
            ") AND NOT EXISTS (SELECT 1 FROM guild_bank_item WHERE item_guid="+n(x.item)+")";
    }
}

int main()
{
    using namespace RepairReview;
    Image x{42,7,900,1234,1000,250,0,100,15};
    assert(Valid(x));
    auto before=ExactRows(x,false), after=ExactRows(x,true);
    assert(before && after && *before!=*after);
    assert(before->find("money=1000)")!=std::string::npos);
    assert(after->find("money=750)")!=std::string::npos);
    assert(before->find("i.durability=0 AND")!=std::string::npos);
    assert(after->find("i.durability=100 AND")!=std::string::npos);
    for (auto const* p : {&*before,&*after})
    {
        assert(p->find("i.guid=900 AND i.owner_guid=42 AND i.itemEntry=1234")!=std::string::npos);
        assert(p->find("v.guid=42 AND v.bag=0 AND v.slot=15")!=std::string::npos);
        assert(p->find("mail_items WHERE item_guid=900")!=std::string::npos);
        assert(p->find("auctionhouse WHERE itemguid=900")!=std::string::npos);
        assert(p->find("guild_bank_item WHERE item_guid=900")!=std::string::npos);
        assert(p->find("account=7 AND deleteDate IS NULL")!=std::string::npos);
    }
    auto bad=x; bad.owner=0; assert(!ExactRows(bad,false));
    bad=x; bad.account=0; assert(!ExactRows(bad,false));
    bad=x; bad.item=0; assert(!ExactRows(bad,false));
    bad=x; bad.entry=0; assert(!ExactRows(bad,false));
    bad=x; bad.cost=0; assert(!ExactRows(bad,false));
    bad=x; bad.cost=1001; assert(!ExactRows(bad,true));
    bad=x; bad.durability=100; assert(!ExactRows(bad,false));
    bad=x; bad.maximum=0; assert(!ExactRows(bad,false));
    bad=x; bad.slot=19; assert(!ExactRows(bad,false));
    bad=x; bad.cost=1000; assert(ExactRows(bad,true)->find("money=0)")!=std::string::npos);
    bad=x; bad.money=std::numeric_limits<std::uint32_t>::max(); bad.cost=1;
    assert(ExactRows(bad,true)->find("money=4294967294)")!=std::string::npos);
}
