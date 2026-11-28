// Demo C: minimal model of BigWorld-style PropertyOwner bubbling (C++, no apollo build needed)
// Verifies: container values attach as PropertyOwner with owner/index, deep changes
//       bubble up the chain to the root Entity, and the root translates the path
//       (leaf->root index sequence) into a property path -- send only the leaf, never reship the whole table.

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

// One change: path is the leaf->root index sequence
struct PropertyChange {
    std::vector<int> path;
};

// Common interface for all nodes that participate in bubbling
struct Owner {
    Owner* parent = nullptr;
    int index = -1;
    virtual ~Owner() = default;

    // On a child change: push our own index onto the path and bubble upward; report at the root
    void bubble(PropertyChange& ch) {
        if (index >= 0) ch.path.push_back(index);
        if (parent) parent->bubble(ch);
        else report(ch);
    }
    virtual void report(const PropertyChange&) {}
};

// Root Entity: translates the path into a readable property path
struct Entity : Owner {
    std::vector<std::string> changes;
    void report(const PropertyChange& ch) override {
        std::string s = "entity";
        for (auto it = ch.path.rbegin(); it != ch.path.rend(); ++it)
            s += ".slot[" + std::to_string(*it) + "]";
        changes.push_back(s);
        printf("  [Entity] 深度变更: %s\n", s.c_str());
    }
};

// Container: holds N Vector3s; on attach, binds parent + index (review §5.1 Ownership Metadata)
struct Vector3 : Owner { float x=0, y=0, z=0; };

struct Container : Owner {
    std::vector<std::unique_ptr<Vector3>> slots;
    explicit Container(Owner* p) { parent = p; index = -1; }  // the container itself is not in the path
    void init(int n) {
        for (int i = 0; i < n; ++i) {
            auto v = std::make_unique<Vector3>();
            v->parent = this;   // child value knows its parent owner
            v->index = i;
            slots.push_back(std::move(v));
        }
    }
    // Gameplay-script equivalent: engine hook triggers bubbling after state.slot(3).z = 4
    Vector3& slot(int i) { return *slots[i]; }
};

int main() {
    printf("===== Demo C: PropertyOwner 冒泡最小模型 =====\n\n");
    Entity entity;
    Container state(&entity);
    state.init(5);

    printf("--- 玩法脚本等价: state.slot(3).z = 4.0 ---\n");
    Vector3& v3 = state.slot(3);
    v3.z = 4.0f;
    PropertyChange ch3;
    v3.bubble(ch3);             // engine hook: child change -> bubbles up to Entity

    printf("\n--- 玩法脚本等价: state.slot(0).x = 1.5 ---\n");
    Vector3& v0 = state.slot(0);
    v0.x = 1.5f;
    PropertyChange ch0;
    v0.bubble(ch0);

    printf("\n===== Demo C 结论 =====\n");
    printf("1. 容器值挂 parent/index，变更沿 owner 链冒泡到根 Entity\n");
    printf("2. path=叶→根 index 序列，根端翻译成属性路径（深度增量）\n");
    printf("3. 只发变更叶子，不整表重发 —— C 相对 B 的架构优势\n");
    printf("4. 代价：apollo 现无此 owner 链，要照搬 PropertyOwner/DataType attach 架构\n");
    return 0;
}
