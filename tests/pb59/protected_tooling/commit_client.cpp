// TEST-ONLY: drives real libmysqlclient COMMIT paths through the PB59 COMMIT relay (matrix group H).
//
// usage: commit_client <socket> <user> <scenario> <tag-a> [<tag-b>]
// The password comes from the environment variable PB59_COMMIT_PASSWORD, never the command line.
// Scenarios: plain (mysql_commit), attributes (mysql_bind_param + "COMMIT"), prepared (mysql_stmt_prepare("COMMIT")
// + mysql_stmt_execute), chain ("COMMIT AND CHAIN", then a second row and "COMMIT").
// Output: one line per step, "<step> ok" or "<step> error <errno>". Exit status is 0 whenever the steps ran.
#include <mysql.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace
{
    bool Step(MYSQL* db, char const* name, std::string const& sql)
    {
        if (mysql_real_query(db, sql.data(), sql.size()) == 0)
        {
            if (MYSQL_RES* res = mysql_store_result(db))
                mysql_free_result(res);
            std::printf("%s ok\n", name);
            return true;
        }
        std::printf("%s error %u\n", name, mysql_errno(db));
        return false;
    }

    std::string Insert(std::string const& tag)
    {
        return "INSERT INTO pb59_commit.t (tag) VALUES ('" + tag + "')";
    }
}

int main(int argc, char** argv)
{
    if (argc < 5)
    {
        std::fprintf(stderr, "usage: commit_client <socket> <user> <scenario> <tag-a> [<tag-b>]\n");
        return 2;
    }
    char const* password = std::getenv("PB59_COMMIT_PASSWORD");
    std::string const scenario = argv[3], a = argv[4], b = argc > 5 ? argv[5] : "";
    MYSQL* db = mysql_init(nullptr);
    unsigned int const timeout = 20;
    mysql_options(db, MYSQL_OPT_READ_TIMEOUT, &timeout);
    mysql_options(db, MYSQL_OPT_WRITE_TIMEOUT, &timeout);
    bool const reconnect = false;
    mysql_options(db, MYSQL_OPT_RECONNECT, &reconnect);
    if (!mysql_real_connect(db, nullptr, argv[2], password, nullptr, 0, argv[1], 0))
    {
        std::printf("connect error %u\n", mysql_errno(db));
        return 0;
    }
    std::printf("connect ok\n");
    if (scenario == "prepared")
    {
        MYSQL_STMT* stmt = mysql_stmt_init(db);
        char const commit[] = "COMMIT";
        if (mysql_stmt_prepare(stmt, commit, std::strlen(commit)) != 0)
        {
            std::printf("prepare error %u\n", mysql_stmt_errno(stmt));
            return 0;
        }
        std::printf("prepare ok\n");
        if (Step(db, "begin", "START TRANSACTION") && Step(db, "insert", Insert(a)))
        {
            if (mysql_stmt_execute(stmt) == 0)
                std::printf("commit ok\n");
            else
                std::printf("commit error %u\n", mysql_stmt_errno(stmt));
        }
        mysql_stmt_close(stmt);
    }
    else if (Step(db, "begin", "START TRANSACTION") && Step(db, "insert", Insert(a)))
    {
        if (scenario == "plain")
        {
            if (mysql_commit(db) == 0)
                std::printf("commit ok\n");
            else
                std::printf("commit error %u\n", mysql_errno(db));
        }
        else if (scenario == "attributes")
        {
            char const* names[] = {"pb59_trace", "commit"};
            MYSQL_BIND binds[2];
            std::memset(binds, 0, sizeof(binds));
            char value0[] = "COMMIT";
            char value1[] = "commit";
            unsigned long length0 = std::strlen(value0), length1 = std::strlen(value1);
            binds[0].buffer_type = MYSQL_TYPE_STRING;
            binds[0].buffer = value0;
            binds[0].length = &length0;
            binds[1].buffer_type = MYSQL_TYPE_STRING;
            binds[1].buffer = value1;
            binds[1].length = &length1;
            if (mysql_bind_param(db, 2, binds, names) != 0)
                std::printf("bind error %u\n", mysql_errno(db));
            Step(db, "commit", "COMMIT");
        }
        else if (scenario == "chain")
        {
            if (Step(db, "commit_chain", "COMMIT AND CHAIN") && Step(db, "insert_b", Insert(b)))
                Step(db, "commit", "COMMIT");
        }
        else
            std::printf("scenario error 0\n");
    }
    mysql_close(db);
    return 0;
}
