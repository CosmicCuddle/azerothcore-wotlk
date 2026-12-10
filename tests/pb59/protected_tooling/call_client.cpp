// TEST-ONLY: step-driven libmysqlclient client for the PB59 prepared CALL conformance fixture (tooling task C).
//
// usage: call_client <socket> <user>      password: environment variable PB59_CALL_PASSWORD
//
// Reads one command per line from stdin (fields separated by a tab) and answers each with one JSON line on stdout:
//   connect
//   query <sql>                    setup statement; every result is drained and recorded
//   call <consumer> <bind> <sql>   mysql_stmt_prepare + mysql_stmt_execute of <sql> (a CALL), consumed by:
//       trace   drains everything and records every API return; no verdict (native client API evidence only)
//       strict  the test's reference consumer (harness interpretation, not a production adapter): exactly one
//               result set of one LONGLONG column and one non-NULL row, then the trailing CALL status, then the end,
//               with SERVER_STATUS_IN_TRANS held throughout. The first deviation poisons the session: the
//               connection is closed at once and nothing further is ever sent on it.
//       naive   negative control: takes the first value of the first row, drains the rest ignoring errors and
//               reports success whenever it got a value
//     <bind> is longlong (the expected scalar) or string4 (a 4-byte string buffer, to show truncation)
//   commit                         sends COMMIT unless the session is poisoned or closed
//   close                          mysql_close
// Every outcome is in the JSON; the exit status is 0 whenever the commands ran.
#include <mysql.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace
{
    std::string Quote(std::string const& in)
    {
        std::string out = "\"";
        for (unsigned char c : in)
        {
            if (c == '"' || c == '\\')
            {
                out += '\\';
                out += static_cast<char>(c);
            }
            else if (c < 0x20)
            {
                char buffer[8];
                std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
                out += buffer;
            }
            else
                out += static_cast<char>(c);
        }
        return out + "\"";
    }

    std::string Bool(bool value) { return value ? "true" : "false"; }

    class Events
    {
    public:
        void Add(std::string const& api, std::string const& fields)
        {
            _items.push_back("{\"api\":" + Quote(api) + fields + "}");
        }

        std::string Json() const
        {
            std::string out = "[";
            for (std::size_t i = 0; i < _items.size(); ++i)
                out += (i ? "," : "") + _items[i];
            return out + "]";
        }

    private:
        std::vector<std::string> _items;
    };

    struct Column
    {
        long long integer = 0;
        char text[4] = {};
        unsigned long length = 0;
        bool isNull = false;
        bool error = false;
    };

    class Client
    {
    public:
        Client(char const* socket, char const* user, char const* password)
            : _socket(socket), _user(user), _password(password)
        {
        }

        void Connect()
        {
            _db = mysql_init(nullptr);
            unsigned int const timeout = 30;
            mysql_options(_db, MYSQL_OPT_READ_TIMEOUT, &timeout);
            mysql_options(_db, MYSQL_OPT_WRITE_TIMEOUT, &timeout);
            bool const ok = mysql_real_connect(_db, nullptr, _user, _password, nullptr, 0, _socket, 0) != nullptr;
            _open = ok;
            Print("{\"step\":\"connect\",\"ok\":" + Bool(ok) + ",\"thread\":" +
                  std::to_string(ok ? mysql_thread_id(_db) : 0) + ConnFields() + "}");
        }

        void Query(std::string const& sql)
        {
            if (!Usable("query"))
                return;
            Events events;
            int rc = mysql_real_query(_db, sql.data(), sql.size());
            events.Add("mysql_real_query", ",\"rc\":" + std::to_string(rc) + ConnFields());
            while (rc == 0)
            {
                if (MYSQL_RES* res = mysql_store_result(_db))
                    mysql_free_result(res);
                rc = mysql_next_result(_db);
                events.Add("mysql_next_result", ",\"rc\":" + std::to_string(rc) + ConnFields());
            }
            Print("{\"step\":\"query\",\"ok\":" + Bool(rc == -1) + ",\"events\":" + events.Json() + ConnFields() +
                  "}");
        }

        void Call(std::string const& consumer, std::string const& bind, std::string const& sql)
        {
            if (!Usable("call"))
                return;
            Events events;
            std::string verdict = "none", stage, reason, value = "null";
            unsigned int const before = Status();
            MYSQL_STMT* stmt = mysql_stmt_init(_db);
            int const prepared = mysql_stmt_prepare(stmt, sql.data(), sql.size());
            events.Add("mysql_stmt_prepare", ",\"rc\":" + std::to_string(prepared) + StmtFields(stmt));
            if (prepared != 0)
                Fail(consumer, events, verdict, stage, reason, "prepare", "prepare failed");
            else
            {
                unsigned long const params = mysql_stmt_param_count(stmt);
                events.Add("mysql_stmt_param_count", ",\"value\":" + std::to_string(params));
                int const executed = mysql_stmt_execute(stmt);
                events.Add("mysql_stmt_execute", ",\"rc\":" + std::to_string(executed) + StmtFields(stmt));
                if (params != 0)
                    Fail(consumer, events, verdict, stage, reason, "prepare", "unexpected parameters");
                else if (executed != 0)
                    Fail(consumer, events, verdict, stage, reason, "execute", "execute failed");
                else if (consumer == "trace")
                    Drain(stmt, bind, events, nullptr);
                else if (consumer == "naive")
                {
                    std::vector<std::string> first;
                    Drain(stmt, bind, events, &first);
                    if (!first.empty())
                    {
                        verdict = "success";
                        value = first.front();
                    }
                    else
                        verdict = "no_value";
                }
                else
                    Strict(stmt, before, events, verdict, stage, reason, value);
            }
            if (_open && !_poisoned)
            {
                mysql_stmt_close(stmt);
                events.Add("mysql_stmt_close", ConnFields());
            }
            else
                mysql_stmt_close(stmt);
            Print("{\"step\":\"call\",\"consumer\":" + Quote(consumer) + ",\"verdict\":" + Quote(verdict) +
                  ",\"stage\":" + Quote(stage) + ",\"reason\":" + Quote(reason) + ",\"value\":" + value +
                  ",\"poisoned\":" + Bool(_poisoned) + ",\"open\":" + Bool(_open) + ",\"events\":" +
                  events.Json() + "}");
        }

        void Commit()
        {
            if (!Usable("commit"))
                return;
            int const rc = mysql_real_query(_db, "COMMIT", 6);
            Print("{\"step\":\"commit\",\"sent\":true,\"rc\":" + std::to_string(rc) + ConnFields() + "}");
        }

        void Close()
        {
            if (_open)
                mysql_close(_db);
            Print("{\"step\":\"close\",\"was_open\":" + Bool(_open) + "}");
            _open = false;
        }

    private:
        // A poisoned or closed session sends nothing.
        bool Usable(char const* step)
        {
            if (_open && !_poisoned)
                return true;
            Print(std::string("{\"step\":\"") + step + "\",\"sent\":false,\"reason\":" +
                  Quote(_poisoned ? "poisoned at " + _poisonStage : "closed") + "}");
            return false;
        }

        void Fail(std::string const& consumer, Events& events, std::string& verdict, std::string& stage,
                  std::string& reason, std::string const& where, std::string const& why)
        {
            verdict = "refused";
            stage = where;
            reason = why;
            if (consumer == "strict")
                Poison(events, where);
        }

        void Poison(Events& events, std::string const& where)
        {
            _poisoned = true;
            _poisonStage = where;
            if (_open)
            {
                mysql_close(_db);
                events.Add("mysql_close", ",\"after\":\"poison\"");
            }
            _open = false;
        }

        unsigned int Status() const { return _open ? _db->server_status : 0; }

        std::string ConnFields() const
        {
            return ",\"errno\":" + std::to_string(_open ? mysql_errno(_db) : 0) + ",\"sqlstate\":" +
                   Quote(_open ? mysql_sqlstate(_db) : "") + ",\"status\":" + std::to_string(Status());
        }

        std::string StmtFields(MYSQL_STMT* stmt) const
        {
            return ",\"errno\":" + std::to_string(mysql_stmt_errno(stmt)) + ",\"sqlstate\":" +
                   Quote(mysql_stmt_sqlstate(stmt)) + ",\"status\":" + std::to_string(Status());
        }

        static std::string Metadata(MYSQL_RES* meta)
        {
            std::string out = "[";
            unsigned int const n = mysql_num_fields(meta);
            MYSQL_FIELD* fields = mysql_fetch_fields(meta);
            for (unsigned int i = 0; i < n; ++i)
                out += std::string(i ? "," : "") + "{\"name\":" + Quote(fields[i].name) + ",\"type\":" +
                       std::to_string(fields[i].type) + ",\"flags\":" + std::to_string(fields[i].flags) +
                       ",\"length\":" + std::to_string(fields[i].length) + ",\"decimals\":" +
                       std::to_string(fields[i].decimals) + ",\"charsetnr\":" + std::to_string(fields[i].charsetnr) +
                       "}";
            return out + "]";
        }

        static std::vector<MYSQL_BIND> Bind(std::vector<Column>& columns, std::string const& bind)
        {
            std::vector<MYSQL_BIND> binds(columns.size());
            if (!binds.empty())
                std::memset(binds.data(), 0, sizeof(MYSQL_BIND) * binds.size());
            for (std::size_t i = 0; i < columns.size(); ++i)
            {
                if (bind == "string4")
                {
                    binds[i].buffer_type = MYSQL_TYPE_STRING;
                    binds[i].buffer = columns[i].text;
                    binds[i].buffer_length = sizeof(columns[i].text);
                }
                else
                {
                    binds[i].buffer_type = MYSQL_TYPE_LONGLONG;
                    binds[i].buffer = &columns[i].integer;
                }
                binds[i].length = &columns[i].length;
                binds[i].is_null = &columns[i].isNull;
                binds[i].error = &columns[i].error;
            }
            return binds;
        }

        static std::string Value(Column const& c, std::string const& bind)
        {
            std::string value = "null";
            if (!c.isNull)
                value = bind == "string4"
                            ? Quote(std::string(c.text, c.length < sizeof(c.text) ? c.length : sizeof(c.text)))
                            : std::to_string(c.integer);
            return "{\"value\":" + value + ",\"is_null\":" + Bool(c.isNull) + ",\"length\":" +
                   std::to_string(c.length) + ",\"error\":" + Bool(c.error) + "}";
        }

        // Records one fetched row; returns the fetch return code.
        int Fetch(MYSQL_STMT* stmt, std::vector<Column> const& columns, std::string const& bind, Events& events)
        {
            int const fetched = mysql_stmt_fetch(stmt);
            std::string values = "[";
            if (fetched == 0 || fetched == MYSQL_DATA_TRUNCATED)
                for (std::size_t i = 0; i < columns.size(); ++i)
                    values += (i ? "," : "") + Value(columns[i], bind);
            events.Add("mysql_stmt_fetch", ",\"rc\":" + std::to_string(fetched) + ",\"columns\":" + values + "]" +
                                               StmtFields(stmt));
            return fetched;
        }

        // Drains every result set, recording each API return. Errors are recorded and end the drain (trace), or
        // are ignored while draining continues where libmysqlclient allows it (naive).
        void Drain(MYSQL_STMT* stmt, std::string const& bind, Events& events, std::vector<std::string>* first)
        {
            for (int set = 0; set < 16; ++set)
            {
                unsigned int const fieldCount = mysql_stmt_field_count(stmt);
                events.Add("mysql_stmt_field_count", ",\"set\":" + std::to_string(set) + ",\"value\":" +
                                                         std::to_string(fieldCount) + ",\"status\":" +
                                                         std::to_string(Status()));
                if (fieldCount > 0)
                {
                    MYSQL_RES* meta = mysql_stmt_result_metadata(stmt);
                    events.Add("mysql_stmt_result_metadata",
                               ",\"columns\":" + (meta ? Metadata(meta) : std::string("null")) + StmtFields(stmt));
                    std::vector<Column> columns(fieldCount);
                    std::vector<MYSQL_BIND> binds = Bind(columns, bind);
                    events.Add("mysql_stmt_bind_result",
                               ",\"rc\":" + std::to_string(mysql_stmt_bind_result(stmt, binds.data()) ? 1 : 0));
                    int const stored = mysql_stmt_store_result(stmt);
                    events.Add("mysql_stmt_store_result", ",\"rc\":" + std::to_string(stored) + StmtFields(stmt));
                    if (stored == 0)
                    {
                        events.Add("mysql_stmt_num_rows",
                                   ",\"value\":" + std::to_string(mysql_stmt_num_rows(stmt)));
                        for (;;)
                        {
                            int const fetched = Fetch(stmt, columns, bind, events);
                            if ((fetched == 0 || fetched == MYSQL_DATA_TRUNCATED) && first && first->empty())
                                first->push_back(columns[0].isNull ? "null" : std::to_string(columns[0].integer));
                            if (fetched != 0 && fetched != MYSQL_DATA_TRUNCATED)
                                break;
                        }
                        mysql_stmt_free_result(stmt);
                    }
                    if (meta)
                        mysql_free_result(meta);
                    if (stored != 0 && !first)
                        return;
                }
                else
                    events.Add("mysql_stmt_affected_rows",
                               ",\"value\":" + std::to_string(static_cast<long long>(mysql_stmt_affected_rows(stmt))));
                int const next = mysql_stmt_next_result(stmt);
                events.Add("mysql_stmt_next_result", ",\"rc\":" + std::to_string(next) + StmtFields(stmt));
                if (next != 0)
                    return;
            }
        }

        // The reference consumer. Every check names the stage it guards; any deviation poisons the session.
        void Strict(MYSQL_STMT* stmt, unsigned int before, Events& events, std::string& verdict, std::string& stage,
                    std::string& reason, std::string& value)
        {
            auto fail = [&](char const* where, std::string const& why)
            {
                verdict = "refused";
                stage = where;
                reason = why;
                Poison(events, where);
            };
            if (!(before & SERVER_STATUS_IN_TRANS))
                return fail("precondition", "no transaction open before the CALL");
            unsigned int const fieldCount = mysql_stmt_field_count(stmt);
            events.Add("mysql_stmt_field_count", ",\"set\":0,\"value\":" + std::to_string(fieldCount));
            if (fieldCount != 1)
                return fail("metadata", "expected one column, got " + std::to_string(fieldCount));
            MYSQL_RES* meta = mysql_stmt_result_metadata(stmt);
            if (!meta)
                return fail("metadata", "no result metadata");
            events.Add("mysql_stmt_result_metadata", ",\"columns\":" + Metadata(meta) + StmtFields(stmt));
            enum_field_types const type = mysql_fetch_fields(meta)[0].type;
            mysql_free_result(meta);
            if (type != MYSQL_TYPE_LONGLONG)
                return fail("metadata", "expected LONGLONG, got type " + std::to_string(type));
            std::vector<Column> columns(1);
            std::vector<MYSQL_BIND> binds = Bind(columns, "longlong");
            if (mysql_stmt_bind_result(stmt, binds.data()) != 0)
                return fail("bind", "bind_result failed");
            int const stored = mysql_stmt_store_result(stmt);
            events.Add("mysql_stmt_store_result", ",\"rc\":" + std::to_string(stored) + StmtFields(stmt));
            if (stored != 0)
                return fail("store", "store_result failed");
            my_ulonglong const rows = mysql_stmt_num_rows(stmt);
            events.Add("mysql_stmt_num_rows", ",\"value\":" + std::to_string(rows));
            if (rows != 1)
                return fail("rows", "expected one row, got " + std::to_string(rows));
            int const fetched = Fetch(stmt, columns, "longlong", events);
            if (fetched != 0)
                return fail("fetch", "fetch returned " + std::to_string(fetched));
            if (columns[0].isNull || columns[0].error)
                return fail("fetch", columns[0].isNull ? "NULL scalar" : "conversion error");
            if (Fetch(stmt, columns, "longlong", events) != MYSQL_NO_DATA)
                return fail("rows", "a second fetch did not end the result");
            mysql_stmt_free_result(stmt);
            int next = mysql_stmt_next_result(stmt);
            events.Add("mysql_stmt_next_result", ",\"rc\":" + std::to_string(next) + StmtFields(stmt));
            if (next != 0)
                return fail("status", next > 0 ? "error after the scalar" : "no trailing CALL status");
            unsigned int const statusFields = mysql_stmt_field_count(stmt);
            events.Add("mysql_stmt_field_count", ",\"set\":1,\"value\":" + std::to_string(statusFields));
            if (statusFields != 0)
                return fail("status", "an extra result set instead of the CALL status");
            next = mysql_stmt_next_result(stmt);
            events.Add("mysql_stmt_next_result", ",\"rc\":" + std::to_string(next) + StmtFields(stmt));
            if (next != -1)
                return fail("end", "results continue after the CALL status");
            if (!(Status() & SERVER_STATUS_IN_TRANS))
                return fail("transaction", "SERVER_STATUS_IN_TRANS cleared by the CALL");
            verdict = "accepted";
            stage = "complete";
            value = std::to_string(columns[0].integer);
        }

        static void Print(std::string const& line)
        {
            std::cout << line << std::endl;
        }

        char const* _socket;
        char const* _user;
        char const* _password;
        MYSQL* _db = nullptr;
        bool _open = false;
        bool _poisoned = false;
        std::string _poisonStage;
    };

    std::vector<std::string> Split(std::string const& line)
    {
        std::vector<std::string> parts;
        std::size_t start = 0;
        for (;;)
        {
            std::size_t const tab = line.find('\t', start);
            parts.push_back(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
            if (tab == std::string::npos)
                return parts;
            start = tab + 1;
        }
    }
}

int main(int argc, char** argv)
{
    if (argc != 3)
    {
        std::fprintf(stderr, "usage: call_client <socket> <user>\n");
        return 2;
    }
    char const* password = std::getenv("PB59_CALL_PASSWORD");
    Client client(argv[1], argv[2], password ? password : "");
    std::string line;
    while (std::getline(std::cin, line))
    {
        std::vector<std::string> const parts = Split(line);
        if (parts[0] == "connect")
            client.Connect();
        else if (parts[0] == "query" && parts.size() == 2)
            client.Query(parts[1]);
        else if (parts[0] == "call" && parts.size() == 4)
            client.Call(parts[1], parts[2], parts[3]);
        else if (parts[0] == "commit")
            client.Commit();
        else if (parts[0] == "close")
            client.Close();
        else
            std::cout << "{\"step\":\"unknown\"}" << std::endl;
    }
    return 0;
}
