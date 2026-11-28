#pragma once

#include "apollo/data/core/data_source.hpp"

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace apollo::data::orm {

class SqlTemplate {
public:
    // P0-5 (C-95 broken-link fix): the orm tree SqlTemplate previously had declarations but no definitions
    // (orm/src/sql_template.cpp implements the legacy apollo::database tree),
    // so applications failed to link. The inline definitions in this header fill the gap (executing via a connection obtained from IDataSource).
    explicit SqlTemplate(std::shared_ptr<apollo::data::core::IDataSource> data_source)
        : data_source_(std::move(data_source)) {
    }

    apollo::data::core::QueryResult query(const std::string& sql) const {
        if (!data_source_) {
            return {};
        }
        auto connection = data_source_->acquire();
        if (!connection) {
            return {};
        }
        return connection->execute_query(sql);
    }

    apollo::data::core::QueryResult update(const std::string& sql) const {
        if (!data_source_) {
            return {};
        }
        auto connection = data_source_->acquire();
        if (!connection) {
            return {};
        }
        return connection->execute_update(sql);
    }

    template <typename T>
    std::vector<T> query(const std::string& sql,
                         const std::function<T(const apollo::data::core::QueryRow&)>& mapper) const {
        auto result = query(sql);
        std::vector<T> out;
        if (!result.ok) {
            return out;
        }
        out.reserve(result.rows.size());
        for (const auto& row : result.rows) {
            out.push_back(mapper(row));
        }
        return out;
    }

    template <typename T>
    std::optional<T> query_for_one(
        const std::string& sql,
        const std::function<T(const apollo::data::core::QueryRow&)>& mapper) const {
        auto values = query<T>(sql, mapper);
        if (values.empty()) {
            return std::nullopt;
        }
        return values.front();
    }

private:
    std::shared_ptr<apollo::data::core::IDataSource> data_source_;
};

} // namespace apollo::data::orm
