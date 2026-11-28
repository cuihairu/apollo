#include "scope_system.hpp"
#include <chrono>
#include <thread>

// ========== Service classes used by the tests ==========

// Database service - should be Singleton
class DatabaseService {
private:
    std::string connectionInfo_;
    static int instanceCount;

public:
    DatabaseService() {
        instanceCount++;
        connectionInfo_ = "mysql://localhost:3306/game_db";
        std::cout << "    [DatabaseService] 构造函数调用！实例 #" << instanceCount << std::endl;
    }

    ~DatabaseService() {
        std::cout << "    [DatabaseService] 析构函数调用！" << std::endl;
    }

    void Connect() {
        std::cout << "    [DatabaseService] 连接到: " << connectionInfo_ << std::endl;
    }

    int GetInstanceCount() const {
        return instanceCount;
    }
};
int DatabaseService::instanceCount = 0;

// Player session - can be Prototype or Thread scope
class PlayerSession {
private:
    std::string playerId_;
    std::string sessionId_;
    static int instanceCount;

public:
    PlayerSession() {
        instanceCount++;
        playerId_ = "unknown";
        sessionId_ = GenerateSessionId();
        std::cout << "    [PlayerSession] 构造函数调用！实例 #" << instanceCount
                  << " (Session: " << sessionId_ << ")" << std::endl;
    }

    ~PlayerSession() {
        std::cout << "    [PlayerSession] 析构函数调用！Session: " << sessionId_ << std::endl;
    }

    void SetPlayerId(const std::string& id) {
        playerId_ = id;
        std::cout << "    [PlayerSession] 设置玩家ID: " << id << " (Session: " << sessionId_ << ")" << std::endl;
    }

    const std::string& GetSessionId() const {
        return sessionId_;
    }

private:
    std::string GenerateSessionId() {
        static int counter = 1000;
        return "session_" + std::to_string(++counter);
    }
};
int PlayerSession::instanceCount = 0;

// Calculator - should be Prototype (a fresh one every time)
class Calculator {
private:
    double value_;
    static int instanceCount;

public:
    Calculator() : value_(0) {
        instanceCount++;
        std::cout << "    [Calculator] 构造函数调用！实例 #" << instanceCount << std::endl;
    }

    ~Calculator() {
        std::cout << "    [Calculator] 析构函数调用！" << std::endl;
    }

    void Add(double num) {
        value_ += num;
        std::cout << "    [Calculator] 加法: " << value_ << std::endl;
    }

    void Reset() {
        value_ = 0;
        std::cout << "    [Calculator] 重置！" << std::endl;
    }
};
int Calculator::instanceCount = 0;

// Thread-local counter
class ThreadLocalCounter {
private:
    int count_;
    std::thread::id threadId_;
    static int instanceCount;

public:
    ThreadLocalCounter() : count_(0) {
        instanceCount++;
        threadId_ = std::this_thread::get_id();
        std::cout << "    [ThreadLocalCounter] 构造函数调用！线程 "
                  << threadId_ << ", 实例 #" << instanceCount << std::endl;
    }

    ~ThreadLocalCounter() {
        std::cout << "    [ThreadLocalCounter] 析构函数调用！线程 " << threadId_ << std::endl;
    }

    void Increment() {
        count_++;
        std::cout << "    [ThreadLocalCounter] 线程 " << threadId_
                  << " 计数: " << count_ << std::endl;
    }
};
int ThreadLocalCounter::instanceCount = 0;

// ========== Test functions ==========

void TestSingletonScope(apollo::ApplicationContext& app) {
    std::cout << "\n========== 测试 Singleton Scope ==========" << std::endl;

    // Fetching several times should yield the same instance
    std::cout << "\n获取 DatabaseService 三次：" << std::endl;
    auto db1 = app.GetBean<DatabaseService>("databaseService");
    auto db2 = app.GetBean<DatabaseService>("databaseService");
    auto db3 = app.GetBean<DatabaseService>("databaseService");

    // Verify it is the same instance
    if (db1.get() == db2.get() && db2.get() == db3.get()) {
        std::cout << "\n✓ 验证通过：三个指针指向同一个实例！" << std::endl;
        std::cout << "  实例总数: " << db1->GetInstanceCount() << std::endl;
    } else {
        std::cout << "\n✗ 验证失败：创建了多个实例！" << std::endl;
    }

    db1->Connect();
}

void TestPrototypeScope(apollo::ApplicationContext& app) {
    std::cout << "\n========== 测试 Prototype Scope ==========" << std::endl;

    // Fetching several times should yield a new instance each time
    std::cout << "\n获取 Calculator 三次：" << std::endl;
    auto calc1 = app.GetBean<Calculator>("calculator");
    auto calc2 = app.GetBean<Calculator>("calculator");
    auto calc3 = app.GetBean<Calculator>("calculator");

    // Verify these are different instances
    if (calc1.get() != calc2.get() && calc2.get() != calc3.get()) {
        std::cout << "\n✓ 验证通过：每次都创建新实例！" << std::endl;
    } else {
        std::cout << "\n✗ 验证失败：实例被复用了！" << std::endl;
    }

    // Test that each instance is independent
    std::cout << "\n测试实例独立性：" << std::endl;
    calc1->Add(10);
    calc2->Add(20);
    calc3->Add(30);

    calc1->Reset();
    calc2->Reset();
    calc3->Reset();
}

void TestThreadScope(apollo::ApplicationContext& app) {
    std::cout << "\n========== 测试 Thread Scope ==========" << std::endl;

    // Fetch on the main thread
    std::cout << "\n主线程获取 ThreadLocalCounter：" << std::endl;
    auto mainCounter = app.GetBean<ThreadLocalCounter>("threadCounter");
    mainCounter->Increment();
    mainCounter->Increment();

    // Create several threads for testing
    std::vector<std::thread> threads;
    for (int i = 1; i <= 3; ++i) {
        threads.emplace_back([&app, i]() {
            std::cout << "\n--- 线程 " << i << " 开始 ---" << std::endl;

            // First fetch within each thread
            auto counter1 = app.GetBean<ThreadLocalCounter>("threadCounter");
            counter1->Increment();
            counter1->Increment();

            // Fetching again in the same thread should give the same instance
            auto counter2 = app.GetBean<ThreadLocalCounter>("threadCounter");
            counter2->Increment();

            // Verify the instance stays the same within one thread
            if (counter1.get() == counter2.get()) {
                std::cout << "  ✓ 线程 " << i << " 内复用同一个实例" << std::endl;
            }

            std::cout << "--- 线程 " << i << " 结束 ---\n" << std::endl;
        });
    }

    // Fetch again on the main thread
    auto mainCounter2 = app.GetBean<ThreadLocalCounter>("threadCounter");
    mainCounter2->Increment();

    // Wait for all threads to finish
    for (auto& t : threads) {
        t.join();
    }

    std::cout << "✓ Thread Scope 测试完成" << std::endl;
}

void MixedScopeTest(apollo::ApplicationContext& app) {
    std::cout << "\n========== 混合 Scope 测试 ==========" << std::endl;

    // Create the task threads
    std::vector<std::thread> threads;
    for (int i = 1; i <= 2; ++i) {
        threads.emplace_back([&app, i]() {
            std::cout << "\n[任务线程 " << i << "] 开始处理请求" << std::endl;

            // Every request fetches a new calculator
            auto calc = app.GetBean<Calculator>("calculator");
            calc->Add(i * 100);

            // But they share the same database connection
            auto db = app.GetBean<DatabaseService>("databaseService");

            // Each thread has its own counter
            auto counter = app.GetBean<ThreadLocalCounter>("threadCounter");
            counter->Increment();

            // Fetching the calculator again should give a new instance
            auto calc2 = app.GetBean<Calculator>("calculator");
            calc2->Add(i * 200);

            // Fetching the database again should give the same instance
            auto db2 = app.GetBean<DatabaseService>("databaseService");

            if (db.get() == db2.get()) {
                std::cout << "  [任务线程 " << i << "] ✓ 数据库实例复用成功" << std::endl;
            }

            std::cout << "[任务线程 " << i << "] 请求处理完成" << std::endl;
        });
    }

    for (auto& t : threads) {
        t.join();
    }
}

// ========== Main function ==========

int main() {
    std::cout << "========================================" << std::endl;
    std::cout << "      Apollo Scope 系统演示程序" << std::endl;
    std::cout << "========================================\n" << std::endl;

    // Create the application context
    apollo::ApplicationContext app;

    // Register beans in different scopes
    std::cout << "注册 Beans..." << std::endl;
    app.RegisterBean<DatabaseService>("databaseService", "singleton");
    app.RegisterBean<PlayerSession>("playerSession", "prototype");  // uses prototype
    app.RegisterBean<Calculator>("calculator", "prototype");
    app.RegisterBean<ThreadLocalCounter>("threadCounter", "thread");

    // Initialize the application
    app.Initialize();

    // Run the various tests
    TestSingletonScope(app);
    TestPrototypeScope(app);
    TestThreadScope(app);
    MixedScopeTest(app);

    // Print the final statistics
    apollo::ScopeManager::Instance().PrintStatistics();

    std::cout << "\n========================================" << std::endl;
    std::cout << "      程序结束" << std::endl;
    std::cout << "========================================" << std::endl;

    return 0;
}