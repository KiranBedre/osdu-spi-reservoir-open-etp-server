/**
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <algorithm>
#include <cctype>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#ifndef _WIN32
#include <sys/time.h>
#endif

#include <oes/core/utils/Assert.h>
#include <oes/core/utils/Json.hpp>
#include <oes/core/utils/RangeUtils.hpp>
#include <fmt/format.h>
#include <fmt/ostream.h>

#include <oes/common/CompressUtils.hpp>

#include <oes/core/utils/config_enter_3rdparty.h>
#include <boost/filesystem/operations.hpp>
#include <boost/algorithm/string/join.hpp>
#include <boost/algorithm/string/split.hpp>
#include <boost/algorithm/string/trim.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/lexical_cast.hpp>
#include <boost/program_options.hpp>
#include <boost/random/mersenne_twister.hpp>
#include "avro/Compiler.hh"
#include "avro/ValidSchema.hh"
#include "avro/NodeImpl.hh"

using std::ostream;
using std::ifstream;
using std::ofstream;
using std::map;
using std::set;
using std::string;
using std::vector;
using avro::NodePtr;
using avro::resolveSymbol;

using boost::lexical_cast;

using avro::ValidSchema;
using avro::compileJsonSchema;

using namespace oes::core;

namespace {

const std::string etp_proto_enum = "Energistics.Etp.v12.Datatypes.Protocol";
const std::string etp_proto_ns_prefix = "Energistics.Etp.v12.Protocol";

std::string enumNameOf(std::string s) {
    s[0] = std::toupper(static_cast<unsigned char>(s[0]));
    return 'e' + s;
}

std::string fieldNameOf(const std::string& s) {
    // TODO: convert all ETP code to new field_ syntax
    //return s + '_';
    return "m_" + s;
}

struct AvroField {
    std::string name_;
    std::string kind_; // scalar, array, map, variant (optional)
    std::vector<std::string> types_;
    std::string default_;

    AvroField() = default;

    static bool parse(JSONReader& json, AvroField& field);
};

enum class MsgKind : uint8_t {
    eNone, eReq, eRes, eAuxRes, eNotif, eChunk
};
enum class MsgRole : uint8_t {
    eNone, eAny, eClient, eServer, eCustomer, eStore, eProducer, eConsumer
};

static MsgRole toMsgRole(const std::string_view s) {
    if (s.empty())              return MsgRole::eNone;
    else if (s == "*")          return MsgRole::eAny;
    else if (s == "client")     return MsgRole::eClient;
    else if (s == "server")     return MsgRole::eServer;
    else if (s == "customer")   return MsgRole::eCustomer;
    else if (s == "store")      return MsgRole::eStore;
    else if (s == "producer")   return MsgRole::eProducer;
    else if (s == "consumer")   return MsgRole::eConsumer;
    assert(false);
    return MsgRole::eNone;
}

struct AvroRecord {
    std::string type_;
    std::string namespace_;
    std::string name_;
    std::string fullName_;
    std::string protocol_;
    std::string msgType_;
    std::string senderRole_; // client/server, customer/store, producer/consumer
    std::string protoRoles_;
    std::string jsonDef_;
    bool multiPart_ = false;

    MsgKind kind_ = MsgKind::eNone;

    std::vector<std::string> enum_symbols_;
    std::vector<int> enum_integral_values_;

    std::vector<AvroField> fields_;
    std::vector<std::string> depends_;
    int depend_level_ = -1;

    AvroRecord() = default;

    bool isEnum() const { return type_ == "enum"; }
    bool isFixed() const { return type_ == "fixed"; }
    bool isRecord() const { return type_ == "record"; }

    bool isProtoMsg() const {
        return isRecord() && protocolId() != -1 && messageTypeId() != -1;
    }

    int protocolId() const {
        return protocol_.empty()? -1: std::atoi(protocol_.c_str());
    }
    int messageTypeId() const {
        OES_ASSERT(protocolId() != -1, ;);
        return msgType_.empty()? -1: std::atoi(msgType_.c_str());
    }

    std::string msgCard() const {
        assert(isProtoMsg());

        return multiPart_? "MultiPart": "SinglePart";
    };

    bool isNotif() const {
        if (boost::starts_with(name_, "Unsolicited")) {
            return true;
        }

        // Changed, Deleted, Revoked, Replaced, Stopped, Truncated, Closed
        if (boost::ends_with(name_, "ed")) {
            return true;
        }
        return false;
    }

    std::string apiType() const {
        assert(isProtoMsg());

        if (isNotif()) {
            return "None";
        }
        if (boost::starts_with(name_, "Get")) {
            return "Get";
        }
        if (boost::starts_with(name_, "Put")) {
            return "Put";
        }
        if (boost::starts_with(name_, "Delete")) {
            return "Del";
        }
        if (boost::starts_with(name_, "Subscribe") ||
            boost::starts_with(name_, "Unsubscribe") ||
            name_.find("Subscription") != std::string::npos
        ) {
            return "Sub";
        }
        // TODO: Deal with exceptions
        return "Misc";
    }

    bool senderRoleIn(const std::vector<MsgRole>& roles) const {
        std::vector<std::string> str_roles;
        boost::split(str_roles, senderRole_, boost::is_any_of(" ,"), boost::algorithm::token_compress_on);
        for (const auto& r : str_roles) {
            const MsgRole role = toMsgRole(r);
            for (MsgRole rhs : roles) {
                if (role == rhs) {
                    return true;
                }
            }
        }
        return false;
    }

    std::string msgKind() const {
        assert(isProtoMsg());

        switch (kind_) {
        case MsgKind::eNone:    break;
        case MsgKind::eReq:     return "Request";
        case MsgKind::eRes:     return "Response";
        case MsgKind::eAuxRes:  return "AuxResponse";
        case MsgKind::eNotif:   return "Notification";
        case MsgKind::eChunk:   return "Chunk";
        }

        assert(false);
        return "";
    }

    static bool parse(JSONReader& json, AvroRecord& rec);
};

bool skipAvroRecord(const AvroRecord& rec) {
    if (rec.fullName_.find(".TemporaryCorral.") != std::string::npos) {
        return true; // cruft apparently
    }
    if (rec.fullName_.find(".PrivateProtocols.") != std::string::npos) {
        return true; // Private protocols are to be ignored
    }
    return false;
}

struct Namespace;

struct EtpSpec {
    std::string namespace_;
    std::string protocol_;
    std::string version_;
    std::vector<AvroRecord> types_;

    std::multimap<int, const AvroRecord*> msgs_by_proto_;
    std::multimap<std::string, const AvroRecord*> types_by_name_;
    std::map<std::string, const AvroRecord*> enums_by_name_;
    std::map<const AvroRecord*, size_t> type2index_;
    std::map<const AvroRecord*, NodePtr> type2node_;
    std::map<NodePtr, const AvroRecord*> node2type_;

    using MsgPair = std::pair<const AvroRecord*, const AvroRecord*>; // request, response
    using MsgPairs = std::vector<MsgPair>;
    MsgPairs all_req_res_pairs_;
    std::map<int, MsgPairs> msg_pairs_by_proto_;
    std::map<int, std::map<int, const AvroRecord*>> proto_msg_by_id_;
    std::map<const AvroRecord*, const AvroRecord*> chunk2req_; // Store::Chunk (was MANUALLY ADDED): chunk -> request it continues

    void initLookupTables();
    void fixupProtocolIds();
    std::string parse(const std::string& filename);
    const AvroRecord* lookupNode(const NodePtr& node);
    std::string lookupProto(int protocolId);

    void classifyMessages();
    void generateAvroSpec(
        const std::string& spec_filename,
        const std::string& compressed, size_t uncompressed_size
    );
    void generateDescribe(const std::string& desc_filename);
    void generateMetadataApi(const std::string& meta_filename);
    void generateProtocolApi(
        const std::string& proto_filename, const std::string& exp_macro
    );
    void generateMsgVariant(std::ostream& os);
    void generateReqVariant(const Namespace& ns, std::ostream& os);
    void generateMsgInfoLookup(const Namespace& ns, std::ostream& os);
};

struct Namespace {
    Namespace() = default;
    Namespace(const avro::Name& qname);
    Namespace(const std::string& nspace);

    bool empty() const;
    Namespace parent() const;
    Namespace remapForEml() const;

    void open(std::ostream& os) const;
    void close(std::ostream& os) const;

    std::string relativeTypename(const avro::Name& qname) const;
    std::string relativeTypename(const std::string& ns, const std::string& sname) const;
    void transitionTo(std::ostream& os, const Namespace& new_ns) const;

    std::string ns_;
    std::vector<std::string> names_;
    bool remapped_ = false;
};

const Namespace avro_ns(avro::Name("avro.Dummy"));

Namespace::Namespace(
    const avro::Name& qname
) : Namespace(qname.ns())
{
}

Namespace::Namespace(
    const std::string& nspace
) : ns_(nspace)
{
    if (ns_.empty()) {
        return;
    }
    boost::split(names_, ns_, boost::is_any_of(".:"), boost::token_compress_on);
}

bool Namespace::empty() const {
    return names_.empty();
}

Namespace Namespace::parent() const {
    Namespace p;
    if (!empty()) {
        p.names_.insert(p.names_.begin(), names_.begin(), --names_.end());
        p.ns_ = boost::join(p.names_, ".");
    }
    return p;
}

Namespace Namespace::remapForEml() const {
    assert(!remapped_);

    Namespace remapped(*this);
    remapped.remapped_ = true;

    if (names_.size() < 3 ||
        names_[0] != "Energistics" ||
        names_[1] != "Etp" ||
        names_[2] != "v12"
    ) {
        return remapped; // exact copy (modulo remapped_ turned ON)
    }

    remapped.names_[0] = "oes";
    remapped.names_[1] = "common";
    remapped.names_[2] = "etp12";
    remapped.ns_ = boost::join(remapped.names_, ".");
    return remapped;
}

void Namespace::open(std::ostream& os) const {
    if (!remapped_) {
        return remapForEml().open(os);
    }

    if (!names_.empty()) {
        os << "namespace " << boost::join(names_, "::") << " {\n\n";
    }
}

void Namespace::close(std::ostream& os) const {
    if (!remapped_) {
        return remapForEml().close(os);
    }

    if (!names_.empty()) {
        os << "} //      " << boost::join(names_, "::") << "\n";
    }
}

std::string Namespace::relativeTypename(const avro::Name& qname) const {
    return relativeTypename(qname.ns(), qname.simpleName());
}

std::string Namespace::relativeTypename(
    const std::string& ns, const std::string& sname
) const {
    Namespace other(ns);

    if (!remapped_) {
        Namespace remapped_other(other.remapForEml());
        return remapForEml().relativeTypename(remapped_other.ns_, sname);
    }

    if (other.ns_ == ns_) {
        return sname;
    }

    // find longest common prefix (std::mismatch in C++17 and newer)
    size_t c = 0;
    const size_t min_len = std::min<>(names_.size(), other.names_.size());
    for (; (c < min_len) && (names_[c] == other.names_[c]); ++c);

    std::ostringstream oss;
    for (size_t i = c; i < other.names_.size(); ++i) {
        oss << other.names_[i] << "::";
    }
    oss << sname;
    return oss.str();
}

void Namespace::transitionTo(std::ostream& os, const Namespace& new_ns) const {
    if (!remapped_) {
        return remapForEml().transitionTo(os, new_ns.remapForEml());
    }

    if (new_ns.ns_ == ns_) {
        return; // already in proper namespace
    }

    close(os);
    if (!empty()) {
        os << '\n';
    }
    new_ns.open(os);
}

struct NodeFrame {
    NodeFrame(
        const NodePtr& node, const std::string& leaf_name = ""
    ) : node_(node)
      , node_type_(node_->type())
      , node_name_(node_->hasName()? node_->name(): avro::Name())
      , leaf_name_(leaf_name)
    {
    }

    NodeFrame(
        const NodePtr& parent, int leafIdx
    ) : NodeFrame(
            parent->leafAt(leafIdx),
            (parent->type() == avro::AVRO_RECORD)? parent->nameAt(leafIdx): ""
        )
    {
    }

    NodePtr node_;
    avro::Type node_type_;
    avro::Name node_name_;
    std::string leaf_name_;
};

class CodeGen {
    size_t unionNumber_;
    std::ostream& os_h_;
    std::ostream& os_hpp_;
    std::ostream& os_cpp_;
    const std::string schemaFile_;
    const std::string headerFile_;
    const bool decode_dynamic_ = false;
    const std::string exportMacro_;
    boost::mt19937 random_;

    NodePtr root_;
    Namespace curr_ns_h_;
    Namespace curr_ns_hpp_;
    Namespace curr_ns_cpp_;
    map<NodePtr, Namespace> union2ns_;
    vector<NodeFrame> stack_;

    EtpSpec* etp_spec_ = nullptr;

    map<NodePtr, string> done;
    set<NodePtr> doing;

    std::string guard();
    std::string generateEnumType(const NodePtr& n);
    std::string cppTypeOf(const NodePtr& n);
    std::string generateFixed(const NodePtr& n);
    std::string generateRecordType(const NodePtr& n);
    std::string unionName();
    std::string generateUnionType(const NodePtr& n);
    std::string generateType(const NodePtr& n);
    std::string generateLeafType(const NodePtr& n, int leafIdx);
    std::string generateDeclaration(const NodePtr& n);
    std::string doGenerateType(const NodePtr& n);
    void generateEnumTraits(const NodePtr& n);
    void generateTraits(const NodePtr& n);
    void generateRecordTraits(const NodePtr& n);
    void generateUnionTraits(const NodePtr& n);
    void emitCopyright();

    std::string enumNameOfNode(const NodePtr& n, int i);
    std::string fieldNameOfNode(const NodePtr& n, int i);

public:
    CodeGen(
        std::ostream& os_h, std::ostream& os_hpp, std::ostream& os_cpp,
        const std::string& schemaFile,
        const std::string& headerFile,
        const std::string& exportMacro
    ) :
        unionNumber_(0), os_h_(os_h), os_hpp_(os_hpp), os_cpp_(os_cpp),
        schemaFile_(schemaFile), headerFile_(headerFile),
        exportMacro_(exportMacro.empty()? "": exportMacro + " "),
        random_(static_cast<uint32_t>(::time(0)))
    { }
    void generate(const ValidSchema& schema, EtpSpec& etp_spec);
};

static string decorate(const avro::Name& name)
{
    return name.simpleName();
}

std::string CodeGen::enumNameOfNode(const NodePtr& n, int i) {
   return enumNameOf(n->nameAt(i));
}

std::string CodeGen::fieldNameOfNode(const NodePtr& n, int i) {
    return fieldNameOf(n->nameAt(i));
}

string CodeGen::generateEnumType(const NodePtr& n)
{
    const AvroRecord* rec = etp_spec_->lookupNode(n);
    OES_ASSERT(rec || (n == root_), return {};);
    OES_ASSERT(rec->isEnum(), return {};);
    OES_ASSERT(n->names(), return {};);
    OES_ASSERT(n->names() == rec->enum_integral_values_.size(), return {};);

    if (skipAvroRecord(*rec)) {
        return {};
    }

    Namespace ns(n->name());
    curr_ns_h_.transitionTo(os_h_, ns);
    curr_ns_h_ = ns;

    auto [p_min_val, p_max_val] = std::minmax_element(
        rec->enum_integral_values_.begin(),
        rec->enum_integral_values_.end()
    );
    OES_ASSERT(*p_min_val >= 0, return {};); // no negative enums

    // OK to deref iterators, since we asserted not empty above.
    const int max_val = *p_max_val;
    const char* int_type = "int";
    if (max_val < (1<<8)) {
        int_type = "uint8_t";
    } else if (max_val < (1<<16)) {
        int_type = "uint16_t";
    } else if (max_val > (1<<31)) {
        int_type = "uint32_t";
    }

    string s = decorate(n->name());
    os_h_ << "enum class " << s << " : " << int_type << "  {\n";
    size_t c = n->names();
    for (size_t i = 0; i < c; ++i) {
        os_h_ << "    " << enumNameOfNode(n, i) << " = " << rec->enum_integral_values_[i] << ",\n";
    }
    os_h_ << "};\n\n";
    return s;
}

string CodeGen::cppTypeOf(const NodePtr& n)
{
    switch (n->type()) {
    case avro::AVRO_STRING:
        return "std::string";
    case avro::AVRO_BYTES:
        return "std::vector<uint8_t>";
    case avro::AVRO_INT:
        return "int32_t";
    case avro::AVRO_LONG:
        return "int64_t";
    case avro::AVRO_FLOAT:
        return "float";
    case avro::AVRO_DOUBLE:
        return "double";
    case avro::AVRO_BOOL:
        return "bool";
    case avro::AVRO_RECORD:
    case avro::AVRO_ENUM:
        return decorate(n->name());
    case avro::AVRO_ARRAY:
        return "std::vector<" + cppTypeOf(n->leafAt(0)) + '>';
    case avro::AVRO_MAP:
        return "std::map<std::string, " + cppTypeOf(n->leafAt(1)) + '>';
    case avro::AVRO_FIXED:
        return "std::array<uint8_t, " + lexical_cast<string>(n->fixedSize()) + '>';
    case avro::AVRO_SYMBOLIC:
        return cppTypeOf(resolveSymbol(n));
    case avro::AVRO_UNION:
        return done[n];
    default:
        return "$Undefined$";
    }
}

static string cppNameOf(const NodePtr& n)
{
    switch (n->type()) {
    case avro::AVRO_NULL:
        return "null";
    case avro::AVRO_STRING:
        return "string";
    case avro::AVRO_BYTES:
        return "bytes";
    case avro::AVRO_INT:
        return "int";
    case avro::AVRO_LONG:
        return "long";
    case avro::AVRO_FLOAT:
        return "float";
    case avro::AVRO_DOUBLE:
        return "double";
    case avro::AVRO_BOOL:
        return "bool";
    case avro::AVRO_RECORD:
    case avro::AVRO_ENUM:
    case avro::AVRO_FIXED:
        return decorate(n->name());
    case avro::AVRO_ARRAY:
        return "array";
    case avro::AVRO_MAP:
        return "map";
    case avro::AVRO_SYMBOLIC:
        return cppNameOf(resolveSymbol(n));
    default:
        return "$Undefined$";
    }
}

string CodeGen::generateFixed(const NodePtr& n) {
    Namespace ns(n->name());
    curr_ns_h_.transitionTo(os_h_, ns);
    curr_ns_h_ = ns;
    os_h_ << "typedef " << cppTypeOf(n)
        << ' ' << decorate(n->name()) << ";\n";
    return cppTypeOf(n);
}

string CodeGen::generateRecordType(const NodePtr& n)
{
    const AvroRecord* rec = etp_spec_->lookupNode(n);
    OES_ASSERT(rec || (n == root_), ;);

    if (skipAvroRecord(*rec)) {
        return {};
    }

    const Namespace ns(n->name());

    size_t c = n->leaves();
    vector<string> types;
    for (size_t i = 0; i < c; ++i) {
        NodePtr field = n->leafAt(i);
        types.push_back(generateLeafType(n, i));

        field = (field->type() == avro::AVRO_SYMBOLIC)? resolveSymbol(field): field;

        // fixup type, if belongs to another namespace
        switch (field->type()) {
        case avro::AVRO_RECORD:
        case avro::AVRO_ENUM:
            assert(field->hasName());
            if (n->name().ns() != field->name().ns()) {
                types.back() = ns.relativeTypename(field->name());
            }
            break;
        case avro::AVRO_ARRAY:
            assert(!field->hasName());
            if (const NodePtr& vec_value_type = field->leafAt(0)) {
                if (vec_value_type->hasName()) {
                    if (n->name().ns() != vec_value_type->name().ns()) {
                        types.back() = "std::vector<" +
                            ns.relativeTypename(vec_value_type->name()) +
                        '>';
                    }
                }
            }
            break;
        case avro::AVRO_MAP:
            if (const NodePtr& map_value_type = field->leafAt(1)) {
                if (map_value_type->hasName()) {
                    if (n->name().ns() != map_value_type->name().ns()) {
                        types.back() = "std::map<"
                            "std::string, " +
                            ns.relativeTypename(map_value_type->name()) +
                        '>';
                    }
                }
            }
            break;
        default:
            break;
        }
    }

    map<NodePtr, string>::const_iterator it = done.find(n);
    if (it != done.end()) {
        return it->second;
    }

    curr_ns_h_.transitionTo(os_h_, ns);
    curr_ns_h_ = ns;

    string decoratedName = decorate(n->name());

    if (rec->isProtoMsg()) {
        os_h_ << "struct " << exportMacro_ << decoratedName << " final : AbstractMessage {\n";
    } else {
        os_h_ << "struct " << exportMacro_ << decoratedName << " {\n";
    }

    for (size_t i = 0; i < c; ++i) {
        os_h_ << "    " << types[i];
        os_h_ << ' ' << fieldNameOfNode(n, i) << ";\n";
    }
    if (c == 0) {
        os_h_ << "    // Warning: No state\n";
    }

    if (c > 0) { // no need for Ctor when type is empty
        curr_ns_cpp_.transitionTo(os_cpp_, ns);
        curr_ns_cpp_ = ns;

        os_h_ << "\n    " << decoratedName << "();\n";
        os_cpp_ << decoratedName << "::" << decoratedName << "(\n";
        const char* init_prefix = ") : ";
        for (size_t i = 0; i < c; ++i) {
            // TODO: Use C++11 value-initialization instead? i.e. value_{}
            // Not until Petrel can move-away from VS2013 (buggy in this area)
            //os_cpp_ << init_prefix << fieldNameOfNode(n, i) << "{}\n";
            os_cpp_ << init_prefix << fieldNameOfNode(n, i) << "(";
            init_prefix = "  , ";
            os_cpp_ << types[i];
            os_cpp_ << "())\n";
        }
        os_cpp_ << "{\n}\n\n";
    }
    // TODO: equals(), for testing
    if (rec->isProtoMsg()) {
        os_h_ << R"C++(
    static avro::ValidSchema schema();
    void encode(avro::Encoder&) const override;
    void decode(avro::Decoder&) override;
)C++";
        if (rec->multiPart_ && rec->fields_.size() == 1 && (
                rec->fields_[0].kind_ == "array" ||
                rec->fields_[0].kind_ == "map"
            )
        ) {
            os_h_ << fmt::format(
                "    auto& range() {{ return {}; }}\n", fieldNameOf(rec->fields_[0].name_)
            );
        }
        os_h_ << fmt::format(
            "\n"
            "    OES_COMMON_ETP12_MESSAGE(\n"
            "        {}, {}, {},\n"
            "        {},({}), {},({})\n"
            "    );\n",
            rec->msgCard(), rec->apiType(), rec->msgKind(),
            etp_spec_->lookupProto(rec->protocolId()), rec->protocol_,
            rec->name_, rec->msgType_
        );
    } else {
        os_h_ << R"C++(
    static avro::ValidSchema schema();
    void encode(avro::Encoder&) const;
    void decode(avro::Decoder&);
)C++";
    }
    os_h_ << "};\n";

    os_h_ << "using " << decoratedName << "_ptr = std::shared_ptr<" << decoratedName << ">;\n\n";
    return decorate(n->name());
}

void makeCanonical(string& s, bool foldCase)
{
    for (char& c : s) {
        if (isalpha(c)) {
            if (foldCase) {
                c = toupper(c);
            }
        } else if (! isdigit(c)) {
            c = '_';
        }
    }
}

string CodeGen::unionName()
{
    if (stack_.size() >= 2) {
        size_t offset = 2;
        std::string field_name = stack_.back().leaf_name_;
        if (field_name.empty()) {
            if (stack_.size() >= 3) {
                // get field_name and struct_name 1-level up the stack
                field_name = stack_[stack_.size()-offset].leaf_name_;
                ++offset;
            }
        }
        assert(!field_name.empty());
        const std::string& struct_name = stack_[stack_.size()-offset].node_name_.simpleName();
        assert(!struct_name.empty());
        std::ostringstream oss;
        oss << struct_name << '_' << field_name << "_u";
        return oss.str();
    }
    string s = schemaFile_;
    string::size_type n = s.find_last_of("/\\");
    if (n != string::npos) {
        s = s.substr(n);
    }
    makeCanonical(s, false);

    return s + "_Union__" + boost::lexical_cast<string>(unionNumber_++) + "__";
}

static void generateConstructor(ostream& os,
    const string& structName, bool initMember,
    const string& type) {
    os << "inline " << structName  << "::" << structName << "() : idx_(0)";
    if (initMember) {
        // TODO: Use C++11 value-initialization instead? i.e. value_{}
        // Not until Petrel can move-away from VS2013 (buggy in this area)
        os << ", value_(" << type << "())";
    }
    os << " { }\n";
}

// Whether this is a special kind of Union, with only two members,
// the first one being the NULL type.
static inline bool isOptionalUnion(const NodePtr& n) {
    if (n->leaves() != 2) {
        return false;
    }
    if (n->leafAt(0)->type() != avro::AVRO_NULL) {
        return false;
    }
    return true;
}

/**
 * Generates a type for union and emits the code.
 * Since unions can encounter names that are not fully defined yet,
 * such names must be declared and the inline functions deferred until all
 * types are fully defined.
 */
string CodeGen::generateUnionType(const NodePtr& n)
{
    if (isOptionalUnion(n)) {
        std::string type = generateLeafType(n, 1);
        if (type == "ErrorInfo") {
            type = "Datatypes::ErrorInfo"; // FIXME: Nasty HACK...
        } else if (type == "ActiveStatusKind") {
            type = "Datatypes::Object::ActiveStatusKind";
        }
        return fmt::format("std::optional<{}>", type);
    }

    const size_t c = n->leaves();

    if (n == root_) {
        // Skip top-level JSON array. No pseudo ALL-TYPES union.
        // Just generate the inner types
        for (size_t i = 0; i < c; ++i) {
            generateLeafType(n, i);
        }
        return "root"; // using unionName() would "waste" _Union__1__ name
    }

    // union types have no name, thus no namespace either.
    // assume it is part of the "outer" type's node namespace.
    assert(stack_.size() >= 2);
    assert(stack_.back().node_ == n);
    NodePtr parent = stack_[stack_.size() - 2].node_;
    if (!parent->hasName()) {
        if (stack_.size() >= 3) {
            // try the grand-parent. Types can nest since etp-1.2-dev12
            parent = stack_[stack_.size() - 3].node_;
        }
    }
    assert(parent->hasName());

    Namespace ns(parent->name());
    curr_ns_h_.transitionTo(os_h_, ns);
    curr_ns_h_ = ns;
    union2ns_.emplace(n, ns);

    vector<string> types;
    vector<string> names;

    set<NodePtr>::const_iterator it = doing.find(n);
    if (it != doing.end()) {
        for (size_t i = 0; i < c; ++i) {
            const NodePtr& nn = n->leafAt(i);
            types.emplace_back(generateDeclaration(nn));
            names.emplace_back(cppNameOf(nn));
        }
    } else {
        doing.insert(n);
        for (size_t i = 0; i < c; ++i) {
            const NodePtr& nn = n->leafAt(i);
            types.emplace_back(generateLeafType(n, i));
            names.emplace_back(cppNameOf(nn));

            // fixup type, if belongs to another namespace
            if (nn->hasName()) {
                NodePtr nnn = (nn->type() == avro::AVRO_SYMBOLIC)? resolveSymbol(nn): nn;
                switch (nnn->type()) {
                case avro::AVRO_RECORD:
                case avro::AVRO_ENUM:
                    if (curr_ns_h_.ns_ != nnn->name().ns()) {
                        types.back() = curr_ns_h_.relativeTypename(nnn->name());
                    }
                    break;
                default:
                    break;
                }
            }
        }
        doing.erase(n);
    }
    if (done.find(n) != done.end()) {
        return done[n];
    }

    const string result = unionName();
    string varname = result;
    varname.back() = 'v';

    auto vartypes(types); // Hack'ish, but pragmatic for now
    if (vartypes[0] == "$Undefined$") {
        vartypes[0] = "std::monostate";
    }

    os_h_ << "using " << varname << " = std::variant<\n    ";
    os_h_ << boost::join(vartypes, ",\n    ");
    os_h_ << "\n>;\n";

    string enumname = result;
    enumname.back() = 'e';

    os_h_ << "enum class " << enumname << " : uint8_t {\n";
    for (size_t i = 0; i < c; ++i) {
        os_h_ << "    " << enumNameOf(names[i]) << ",\n";
    }
    os_h_ << "};\n\n";

    return varname;
}

std::string CodeGen::generateLeafType(const NodePtr& n, int leafAt) {
    NodePtr nn = (n->type() == avro::AVRO_SYMBOLIC) ?  resolveSymbol(n) : n;

    stack_.emplace_back(nn, leafAt);
    std::string result = generateType(stack_.back().node_);
    stack_.pop_back();
    return result;
}

/**
 * Returns the type for the given schema node and emits code to os.
 */
string CodeGen::generateType(const NodePtr& n)
{
    NodePtr nn = (n->type() == avro::AVRO_SYMBOLIC) ?  resolveSymbol(n) : n;

    map<NodePtr, string>::const_iterator it = done.find(nn);
    if (it != done.end()) {
        return it->second;
    }
    string result = doGenerateType(nn);
    if (!result.empty()) {
        done[nn] = result;
    }
    return result;
}

string CodeGen::doGenerateType(const NodePtr& n)
{
    switch (n->type()) {
    case avro::AVRO_STRING:
    case avro::AVRO_BYTES:
    case avro::AVRO_INT:
    case avro::AVRO_LONG:
    case avro::AVRO_FLOAT:
    case avro::AVRO_DOUBLE:
    case avro::AVRO_BOOL:
    case avro::AVRO_NULL:
        return cppTypeOf(n);
    case avro::AVRO_FIXED:
        return generateFixed(n);
    case avro::AVRO_ARRAY:
        return "std::vector<" + generateLeafType(n, 0) + '>';
    case avro::AVRO_MAP:
        return "std::map<std::string, " + generateLeafType(n, 1) + '>';
    case avro::AVRO_RECORD:
        return generateRecordType(n);
    case avro::AVRO_ENUM:
        return generateEnumType(n);
    case avro::AVRO_UNION:
        return generateUnionType(n);
    default:
        break;
    }
    return "$Undefined$";
}

string CodeGen::generateDeclaration(const NodePtr& n)
{
    NodePtr nn = (n->type() == avro::AVRO_SYMBOLIC) ?  resolveSymbol(n) : n;
    switch (nn->type()) {
    case avro::AVRO_STRING:
    case avro::AVRO_BYTES:
    case avro::AVRO_INT:
    case avro::AVRO_LONG:
    case avro::AVRO_FLOAT:
    case avro::AVRO_DOUBLE:
    case avro::AVRO_BOOL:
    case avro::AVRO_NULL:
    case avro::AVRO_FIXED:
        return cppTypeOf(nn);
    case avro::AVRO_ARRAY:
        return "std::vector<" + generateDeclaration(nn->leafAt(0)) + '>';
    case avro::AVRO_MAP:
        return "std::map<std::string, " + generateDeclaration(nn->leafAt(1)) + '>';
    case avro::AVRO_RECORD:
        os_h_ << "struct " << cppTypeOf(nn) << ";\n";
        return cppTypeOf(nn);
    case avro::AVRO_ENUM:
        return generateEnumType(nn);
    case avro::AVRO_UNION:
        // FIXME: When can this happen?
        return generateUnionType(nn);
    default:
        break;
    }
    return "$Undefuned$";
}

void CodeGen::generateEnumTraits(const NodePtr& n)
{
    assert(n->hasName());
    string dname = decorate(n->name());
    string fn = avro_ns.relativeTypename(n->name());
    size_t c = n->names();
    std::string first = enumNameOfNode(n, 0);
    std::string last  = enumNameOfNode(n, c - 1);

    const std::string& ns = n->name().ns();
    if (!ns.empty()) {
        first = avro_ns.relativeTypename(ns, dname + "::" + first);
        last  = avro_ns.relativeTypename(ns, dname + "::" + last);
    }

    //os_hpp_
    //    << "template<> struct codec_traits<" << fn << "> {\n"
    //    << "    using " << fn << ";\n"
    //    << "    static void encode(Encoder& e, const " << n->name().simpleName() << "& v) {\n"
    //    << "        v.encode(e);\n"
    //    << "    }\n"
    //    << "    static void decode(Decoder& d, " << n->name().simpleName() << "& v) {\n"
    //    << "        v.decode(d);\n"
    //    << "    }\n"
    //    << "};\n\n";

    os_hpp_
        << "template <>\n"
        << "struct codec_traits<" << fn << "> {\n"
        << "    static void encode(Encoder& e, " << fn << " v) {\n"
        << "        ensure_in_range(int(v), \"encoded\");\n"
        << "        e.encodeEnum(int(v));\n"
        << "    }\n"
        << "    static void decode(Decoder& d, " << fn << "& v) {\n"
        << "        const int index = static_cast<int>(d.decodeEnum());\n"
        << "        ensure_in_range(index, \"decoded\");\n"
        << "        v = static_cast<" << fn << ">(index);\n"
        << "    }\n"
        // FIXME: There could be holes, i.e. in-range may not be enough
        << "    static void ensure_in_range(int v, const char* what) {\n"
        << "        if (v < int(" << first << ") ||\n"
        << "            v > int(" << last << ")\n"
        << "        ) {\n"
        << "            std::ostringstream oss;\n"
        << "            oss << \"Error: Enum value \" << v << \" is out of bound for \"\n"
        << "                \"" << fn << "\"\n"
        << "                \" and cannot be \" << what;\n"
        << "            throw avro::Exception(oss.str());\n"
        << "        }\n"
        << "    }\n"
        << "};\n\n";
}

void CodeGen::generateRecordTraits(const NodePtr& n)
{
    const AvroRecord* rec = etp_spec_->lookupNode(n);
    if (skipAvroRecord(*rec)) {
        return;
    }

    size_t c = n->leaves();
    for (size_t i = 0; i < c; ++i) {
        generateTraits(n->leafAt(i));
    }

    assert(n->hasName());
    string fn = avro_ns.relativeTypename(n->name());
    string sn = n->name().simpleName();

    os_hpp_
        << "template <>\n"
        << "struct codec_traits<" << fn << "> {\n"
        << "    using Record_t = " << fn << ";\n"
        << "    static void encode(Encoder& e, const Record_t& r) { r.encode(e); }\n"
        << "    static void decode(Decoder& d,       Record_t& r) { r.decode(d); }\n"
        << "};\n\n";

    Namespace ns(n->name());
    curr_ns_cpp_.transitionTo(os_cpp_, ns);
    curr_ns_cpp_ = ns;

    // TODO: Make schema()'s impl "standalone", leveraging the generated schema()
    //       of other types in this same "root union type" we are processing.
    os_cpp_
        << "avro::ValidSchema " << sn << "::schema() {\n";
    os_cpp_
    << "#ifndef OES_EML_ETP12_NO_AVRO_JSON\n"
    << "    static const auto schema__(::oes::common::getValidSchemaOfType12(\n";
    os_cpp_
        << "        \"" << n->name().fullname() << "\"\n"
        << "    ));\n"
        << "    return schema__;\n"
        << "#else\n"
        << "    throw avro::Exception(\"Unsupported Operation in this build\");\n"
        << "#endif\n"
        << "}\n";

    os_cpp_ << "void " << sn << "::encode(avro::Encoder&" << (c? " e": "") << ") const {\n";

    for (size_t i = 0; i < c; ++i) {
        os_cpp_ << "    avro::encode(e, " << fieldNameOfNode(n, i) << ");\n";
    }
    os_cpp_ << "}\n";

    os_cpp_ << "void " << sn << "::decode(avro::Decoder&" << (c? " d": "") << ") {\n";
    if (decode_dynamic_) {
        os_cpp_ << "    if (avro::ResolvingDecoder *rd =\n";
        os_cpp_ << "        dynamic_cast<avro::ResolvingDecoder *>(&d)) {\n";
        os_cpp_ << "        const std::vector<size_t> fo = rd->fieldOrder();\n";
        os_cpp_ << "        for (size_t it : fo.) {\n";
        os_cpp_ << "            switch (it) {\n";
        for (size_t i = 0; i < c; ++i) {
            os_cpp_ << "            case " << i << ":\n";
            os_cpp_ << "                avro::decode(d, " << fieldNameOfNode(n, i) << ");\n";
            os_cpp_ << "                break;\n";
        }
        os_cpp_ << "            default:\n";
        os_cpp_ << "                break;\n";
        os_cpp_ << "            }\n";
        os_cpp_ << "        }\n";
        os_cpp_ << "    } else {\n";

        for (size_t i = 0; i < c; ++i) {
            os_hpp_ << "        avro::decode(d, " << fieldNameOfNode(n, i) << ");\n";
        }
        os_hpp_ << "    }\n";
    } else {
        for (size_t i = 0; i < c; ++i) {
            os_cpp_ << "    avro::decode(d, " << fieldNameOfNode(n, i) << ");\n";
        }
    }
    os_cpp_ << "}\n\n";
}

void CodeGen::generateUnionTraits(const NodePtr& n)
{
    size_t c = n->leaves();

    for (size_t i = 0; i < c; ++i) {
        const NodePtr& nn = n->leafAt(i);
        generateTraits(nn);
    }
}

void CodeGen::generateTraits(const NodePtr& n)
{
    switch (n->type()) {
    case avro::AVRO_STRING:
    case avro::AVRO_BYTES:
    case avro::AVRO_INT:
    case avro::AVRO_LONG:
    case avro::AVRO_FLOAT:
    case avro::AVRO_DOUBLE:
    case avro::AVRO_BOOL:
    case avro::AVRO_NULL:
        break;
    case avro::AVRO_RECORD:
        generateRecordTraits(n);
        break;
    case avro::AVRO_ENUM:
        generateEnumTraits(n);
        break;
    case avro::AVRO_ARRAY:
    case avro::AVRO_MAP:
        generateTraits(n->leafAt(n->type() == avro::AVRO_ARRAY ? 0 : 1));
        break;
    case avro::AVRO_UNION:
        generateUnionTraits(n);
        break;
    case avro::AVRO_FIXED:
        break;
    default:
        break;
    }
}

void generatedFileCopyright(std::ostream& os) {
    os << "// WARNING: DO NOT EDIT: SharedComponents/src/bin/etpgencpp Generated File\n";

    const char* license = R"(
// ============================================================================
// Copyright 2018-2026 Emerson Paradigm Holding LLC. All rights reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
// ============================================================================

)";

    os << license;
}

void CodeGen::emitCopyright()
{
    os_h_   << "#pragma once\n";
    os_hpp_ << "#pragma once\n";
    os_cpp_ << "#pragma once\n";

    generatedFileCopyright(os_h_);
    generatedFileCopyright(os_hpp_);
    generatedFileCopyright(os_cpp_);
}

string CodeGen::guard()
{
    string h = headerFile_;
    makeCanonical(h, true);
    return h + "_" + lexical_cast<string>(random_()) + "__H_";
}

std::string myBasename(const std::string& filename) {
    std::string base = filename;
    size_t pos = base.rfind('/');
    if (pos == std::string::npos) {
        pos = base.rfind('\\');
    }
    if (pos != std::string::npos) {
        base = base.substr(pos + 1);
    }
    return base;
}

void CodeGen::generate(const ValidSchema& schema, EtpSpec& etp_spec) {
    etp_spec_ = &etp_spec;

    emitCopyright();

    stack_.emplace_back(root_ = schema.root());
    //etp_spec.generateMsgVariant(os_h_); Disabled for now
    generateType(root_);
    stack_.pop_back();

    unionNumber_ = 0;

    curr_ns_hpp_ = avro_ns;
    curr_ns_hpp_.open(os_hpp_);

    generateTraits(root_);

    curr_ns_h_  .close(os_h_);
    curr_ns_hpp_.close(os_hpp_);
    curr_ns_cpp_.close(os_cpp_);
    {
        Namespace main_ns("oes::common::etp12");
        os_h_ << '\n';
        main_ns.open(os_h_);
        //etp_spec.generateReqVariant(main_ns, os_h_); Disabled for now
        etp_spec.generateMsgInfoLookup(main_ns, os_h_);
        main_ns.close(os_h_);
    }
    os_h_.flush();
    os_hpp_.flush();
    os_cpp_.flush();

    etp_spec_ = nullptr;
}

namespace po = boost::program_options;

static const string INCLUDE_PREFIX("include-prefix");
static const string NO_UNION_TYPEDEF("no-union-typedef");

bool readFullyFromStdin(std::vector<char>& buffer) {
    std::string line;
    while (std::getline(std::cin, line)) {
        buffer.insert(buffer.end(), line.begin(), line.end());
        buffer.push_back('\n');
    }
    return true;
}

bool readFully(const std::string& filename, std::vector<char>& buffer) {
    if (filename == "-") {
        return readFullyFromStdin(buffer);
    }

    // read the whole file into a buffer.
    // FIXME: current json_parse requires an in-memory buffer
    std::ifstream ifs(filename.c_str(), std::ios::binary | std::ios::ate);
    if (!ifs.good()) {
        return false;
    }
    std::ifstream::pos_type pos = ifs.tellg();
    std::streamoff size = pos;
    if (size == 0) {
        return true;
    }
    buffer.resize(size);

    ifs.seekg(0, std::ios::beg);
    ifs.read(&buffer[0], size);
    return ifs.good() && ifs.tellg() == pos;
}

bool nextString(JSONReader& json, std::string& dest) {
    OES_ASSERT(json.next() == JSON_STRING, return false;);
    dest = json.get_string_or_null();
    return true;
}

void EtpSpec::initLookupTables() {
    if (!types_by_name_.empty() || types_.empty()) {
        return;
    }

    size_t idx = 0;
    for (const AvroRecord& rec : types_) {
        type2index_.emplace(&rec, idx++);
        //types_by_name_.emplace(rec.name_, &rec);
        types_by_name_.emplace(rec.fullName_, &rec);

        if (rec.isRecord()) {
            // can be -1, grouping all "protocol-less" records
            msgs_by_proto_.emplace(rec.protocolId(), &rec);
        } else if (rec.isEnum()) {
            enums_by_name_.emplace(rec.fullName_, &rec);
        }
    }
}

// FIXME: HACK
void EtpSpec::fixupProtocolIds() {
    auto found = enums_by_name_.find(etp_proto_enum);
    OES_ASSERT(found != enums_by_name_.end(), return;);
    const AvroRecord& proto_enum = *found->second;
    for (size_t i = 0; i < proto_enum.enum_symbols_.size(); ++i) {
        const std::string& symbol = proto_enum.enum_symbols_[i];
        int& value = const_cast<int&>(proto_enum.enum_integral_values_[i]);
        bool proto_found = false;
        for (const auto& entry : msgs_by_proto_) {
            if (entry.first != -1) {
                if (boost::ends_with(entry.second->namespace_, "." + symbol)) {
                    const int proto_id = entry.second->protocolId();
                    OES_ASSERT(value == i || value == proto_id, ;);
                    value = proto_id;
                    proto_found = true;
                }
            }
        }
        if (!proto_found) {
            std::cerr << "Warning: No messages found to confirm protocolId: "
                << symbol << '(' << value << ')' << std::endl;
        }
    }
}

const AvroRecord* EtpSpec::lookupNode(const NodePtr& node) {
    initLookupTables();

    if (!node2type_.empty()) {
        auto found = node2type_.find(node);
        if (found != node2type_.end()) {
            return found->second;
        }
    }

    std::vector<const AvroRecord*> candidates;
    const bool has_name = node->hasName();
    const size_t name_count = node->names();
    const std::string name = node->name().fullname();
    for (const auto& entry : range_of(types_by_name_.equal_range(name))) {
        candidates.emplace_back(entry.second);
    }

    if (candidates.empty()) {
        return nullptr; // not found
    }
    if (candidates.size() == 1) {
        const AvroRecord* rec = candidates[0];
        node2type_.emplace(node, rec);
        type2node_.emplace(rec, node);
        return rec; // exact match
    }

    // Ambiguous. several types have the same name, but in different namespaces.
    // Use "poor" heuristic... prefer type with lowest index, unless seen its node previously.
    size_t min_idx = types_.size();
    for (const AvroRecord* rec : candidates) {
        auto found = type2node_.find(rec);
        if (found != type2node_.end()) {
            continue; // we've seen that node before, so cannot be that one
        }
        size_t idx = type2index_[rec];
        min_idx = std::min<>(idx, min_idx);
    }

    if (min_idx == types_.size()) {
        return nullptr; // not found
    }
    const AvroRecord* rec = &types_[min_idx];
    node2type_.emplace(node, rec);
    type2node_.emplace(rec, node);
    return rec;
}

std::string EtpSpec::lookupProto(int protocolId) {
    auto found = enums_by_name_.find(etp_proto_enum);
    OES_ASSERT(found != enums_by_name_.end(), return std::string(););
    const AvroRecord& proto_enum = *found->second;
    for (size_t i = 0; i < proto_enum.enum_symbols_.size(); ++i) {
        const std::string& symbol = proto_enum.enum_symbols_[i];
        const int proto_id = proto_enum.enum_integral_values_[i];

        if (protocolId == proto_id) {
            return symbol;
        }
    }
    return std::string(); // not found
}

bool copyJson(JSONReader& reader, JSONWriter& writer);

bool AvroField::parse(JSONReader& json, AvroField& field) {
    const bool parse_ok = json_parse_object(json, 0, 3, [&json, &field]() -> bool {
        if (json.is_key("name")) {
            return nextString(json, field.name_);
        } else if (json.is_key("default")) {
            // Can be a string, a number, an array, an enum value, a type (for variant)
            switch (json.next()) {
            case JSON_ARRAY_BEGIN:
            case JSON_OBJECT_BEGIN:
                json.skip_current(); break;
            default:
                field.default_ = json.token().to_string();
            }
            return true;
        } else if (json.is_key("type")) {
            switch (json.peek()) {
            case JSON_STRING:
                field.types_.emplace_back();
                return nextString(json, field.types_.back());

            case JSON_ARRAY_BEGIN:
                field.kind_ = "variant";
                return json.parse_array([&json, &field]() {
                    field.types_.emplace_back();
                    return nextString(json, field.types_.back());
                });

            // FIXME: Types can next, e.g. a map of array of ChanChangeAnnot, see below
            //        Properly implement that case, for rather ad-hoc code as work-around
            /*
    {
      "type": "record",
      "namespace": "Energistics.Etp.v12.Datatypes.ChannelData",
      "name": "ChannelChangeResponseInfo",
      "fields": [ ...,
        {
          "name": "channelChanges",
          "type": {
            "type": "map",
            "values": {
              "type": "array",
              "items": "Energistics.Etp.v12.Datatypes.ChannelData.ChannelChangeAnnotation"
            }
          }
        }
      ], ...
    },
            */

            case JSON_OBJECT_BEGIN:
                return json_parse_object(json, 0, 3, [&json, &field]() -> bool {
                    if (json.is_key("type")) {
                        return nextString(json, field.kind_);
                    } else if (json.is_key("values")) {
                        switch (json.peek()) {
                        case JSON_STRING:
                            field.types_.emplace_back();
                            return nextString(json, field.types_.back());
                        case JSON_OBJECT_BEGIN: { // See FIXME above
                            std::string nested_type;
                            const bool nested_type_ok = json_parse_object(json, 0, 2, [&json, &nested_type]() -> bool {
                                if (json.is_key("type")) {
                                    std::string subtype;
                                    if (nextString(json, subtype)) {
                                        OES_ASSERT(nested_type.empty(), ;);
                                        nested_type = subtype;
                                        return true;
                                    }
                                    return false;
                                } else if (json.is_key("items")) {
                                    // FIXME: Could be an array too? See "items" below
                                    std::string subtype_items;
                                    if (nextString(json, subtype_items)) {
                                        OES_ASSERT(!nested_type.empty(), ;);
                                        nested_type += " of ";
                                        nested_type += subtype_items;
                                        return true;
                                    }
                                    return false;
                                }
                                std::cerr << "Warning: Unknown Avro field nested-type JSON key: " << json.get_key() << std::endl;
                                return json.skip_next(); // don't fail on unknown keys, just warn
                            });
                            field.types_.emplace_back(nested_type);
                            return nested_type_ok;
                        }
                        default:
                            std::cerr << "Warning: Unexpected JSON value for Field's \"values\" attribute" << std::endl;
                            return false;
                        }
                    } else if (json.is_key("items")) {
                        switch (json.peek()) {
                        case JSON_STRING:
                            field.types_.emplace_back();
                            return nextString(json, field.types_.back());
                        case JSON_ARRAY_BEGIN:
                            return json.parse_array([&json, &field]() {
                                field.types_.emplace_back();
                                return nextString(json, field.types_.back());
                            });
                        default:
                            std::cerr << "Warning: Unexpected JSON value for Field's \"items\" attribute" << std::endl;
                            return false;
                        }
                    }
                    std::cerr << "Warning: Unknown Avro field type JSON key: " << json.get_key() << std::endl;
                    return json.skip_next(); // don't fail on unknown keys, just warn
                });

            default:
                return false;
            }
        }

        std::cerr << "Warning: Unknown Avro field JSON key: " << json.get_key() << std::endl;
        return json.skip_next(); // don't fail on unknown keys, just warn
    });

    if (field.kind_ == "variant" && field.types_.size() == 2) {
        if (field.types_[0] == "null") {
            field.kind_ = "optional";
            std::swap(field.types_[0], field.types_[1]);
            field.types_.resize(1);
        } else if (field.types_[1] == "null") {
            field.kind_ = "optional";
            field.types_.resize(1);
        }
    }

    if (field.kind_ == "variant") {
        OES_ASSERT(field.types_.size() > 1, ;);
    } else if (field.kind_ == "array") {
        // New ArrayOfNullableXyz array types in ETP 1.2 dev12,
        // with possible types [ null, xyz ], and xyz in ( boolean, int, long)
        OES_ASSERT(field.types_.size() >= 1, ;);
    } else {
        OES_ASSERT(field.types_.size() == 1, ;);
    }
    OES_ASSERT(parse_ok, ;);
  //std::cout << "Parse " << (parse_ok? "OK": "KO") << ": " << field.name_ << std::endl;

    return parse_ok;
}

bool AvroRecord::parse(JSONReader& json, AvroRecord& rec) {
    // Copy the JSON definition of the type "as-is",to later dump it into SQLite.
    // We "rewind" later (via rollback_to()), for "actual" parsing.
    JSONReader::SavePoint here = json.savepoint();
    std::ostringstream oss;
    JSONWriter json_writer(oss);
    copyJson(json, json_writer);
    json.rollback_to(here);
    rec.jsonDef_ = oss.str(); // unformatted, on single line.
    here.reset();

    const bool parse_ok = json_parse_object(json, 0, 32, [&json, &rec]() -> bool {
             if (json.is_key("type"))           { return nextString(json, rec.type_); }
        else if (json.is_key("namespace"))      { return nextString(json, rec.namespace_); }
        else if (json.is_key("name"))           { return nextString(json, rec.name_); }
        else if (json.is_key("fullName"))       { return nextString(json, rec.fullName_); }
        else if (json.is_key("protocol"))       { return nextString(json, rec.protocol_); }
        else if (json.is_key("messageType"))    { return nextString(json, rec.msgType_); }
        else if (json.is_key("senderRole"))     { return nextString(json, rec.senderRole_); }
        else if (json.is_key("protocolRoles"))  { return nextString(json, rec.protoRoles_); }
        else if (json.is_key("multipartFlag"))  {
            const auto evt = json.next();
            OES_ASSERT(evt == JSON_TRUE || evt == JSON_FALSE, return false;);
            rec.multiPart_ = json.get_boolean();
            return true;
        } else if (json.is_key("size")) {
            OES_ASSERT(rec.isFixed(), ;);
            OES_ASSERT(json.next() == JSON_NUMBER, return false;);
            const int size = json.get_int();
            OES_UNUSED(size); // we don't need it, Avro knows about it too anyway.
            return true;
        } else if (json.is_key("depends")) {
            return json.try_parse_array([&json, &rec]() {
                return nextString(json, rec.depends_.emplace_back());
            });
        } else if (json.is_key("fields")) {
            OES_ASSERT(rec.isRecord(), ;);
            // info in Avro too, but easier to process ourself for SQLite dump
            return json_parse_array(json, rec.fields_);
        } else if (json.is_key("symbols")) {
            OES_ASSERT(rec.isEnum(), ;); // Enums only
            return json.parse_array(
                [&json, &rec]() {
                    std::string symbol;
                    if (nextString(json, symbol)) {
                        rec.enum_integral_values_.emplace_back(
                            static_cast<int>(rec.enum_symbols_.size())
                        );
                        rec.enum_symbols_.emplace_back(symbol);
                        return true;
                    } else {
                        return false;
                    }
                }
            );
        }

        std::cerr << "Warning: Unknown Avro type JSON key: " << json.get_key() << std::endl;
        return json.skip_next(); // don't fail on unknown keys, just warn
    });

    OES_ASSERT(rec.isFixed() || rec.isEnum() || rec.isRecord(), ;);
    OES_ASSERT(rec.fullName_ == (rec.namespace_ + '.' + rec.name_), ;);
  //std::cout << "Parse " << (parse_ok? "OK": "KO") << ": " << rec.fullName_ << std::endl;

    return parse_ok;
}

bool parseTypes(JSONReader& json, std::string& dest) {
    std::vector<AvroRecord> records;
    return json_parse_array(json, records);
}

// TODO: Move to JSONReader
bool copyJson(JSONReader& reader, JSONWriter& writer) {
    // FIXME: reader.current() always returns JSON_END here.
    JSONReader::Scope nested(reader.scope()); // throws if not an a value
    for (auto curr = nested->next(); curr != JSON_END; curr = nested->next()) {
        switch (curr) {
        case JSON_NULL:         writer.json_null(); break;
        case JSON_TRUE:         writer.json_true(); break;
        case JSON_FALSE:        writer.json_false(); break;
        case JSON_STRING:       writer.string(nested->get_string()); break;

        case JSON_NUMBER:
            // FIXME: very large positive integers, between max(int64) and max(uint64)
            // TODO: Keep exact formatting, by writing the token "as-is"
            if (nested->is_integral()) {
                writer.number(nested->get_int64_t());
            } else {
                writer.number(nested->get_double());
            }
            break;

        case JSON_OBJECT_BEGIN: writer.push_object(); break;
        case JSON_OBJECT_KEY:   writer.key(nested->get_key()); break;
        case JSON_OBJECT_END:   writer.pop_object(); break;

        case JSON_ARRAY_BEGIN:  writer.push_array(); break;
        case JSON_ARRAY_END:    writer.pop_array(); break;
        default: break;
        }
    }
    return true;
}

template <typename T>
typename T::size_type unique_key_count(const T& mmap) {
    if (mmap.size() < 2U) {
        return mmap.size();
    }

    typename T::size_type count = 0;
    for (auto iter = mmap.begin(); iter != mmap.end(); iter = mmap.upper_bound(iter->first)) {
        ++count;
    }
    return count;
}

// Returns array of types as JSON text, i.e. removes the "outer" top-level object
// which "native" AVRO does not know how to parse.
std::string EtpSpec::parse(const std::string& filename) {
    std::vector<char> buffer;
    if (!readFully(filename, buffer)) {
        throw std::runtime_error("Reading " + filename);
    }

    JSONParserOptions options;
    JSONReader json(&buffer[0], buffer.size(), options);

    const bool parse_ok = json_parse_object(json, 0, 32, [&json, this]() -> bool {
             if (json.is_key("namespace"))  { return nextString(json, namespace_); }
        else if (json.is_key("protocol"))   { return nextString(json, protocol_); }
        else if (json.is_key("version"))    { return nextString(json, version_); }
        else if (json.is_key("types"))      { return json_parse_array(json, types_); }

        std::cerr << "Warning: Unknown top-level JSON key: " << json.get_key() << std::endl;
        return true; // don't fail on unknown keys, just warn
    });
    if (!parse_ok || types_.empty()) {
        return "";
    }

    initLookupTables();
    fixupProtocolIds();
    const size_t no_proto = msgs_by_proto_.count(-1);
    const size_t proto_count = (unique_key_count(msgs_by_proto_) - (no_proto? 1: 0));
    std::cout << "Parsed " << types_.size() << " types: "
        << (msgs_by_proto_.size() - no_proto) << " messages of "
        << proto_count << " protocols; "
        << no_proto << " other records; "
        << enums_by_name_.size() << " enums.\n" << std::endl;

    // Pass#1: Gather Namespaces
    struct NSInfo {
        std::string name_;
        int32_t id_ = -1;
        int recs_ = 0;
        int enums_ = 0;
        std::set<std::string> depend_ns_;
        std::set<std::string> merged_ns_;

        bool has_deps() const {
            return !depend_ns_.empty();
        }
        bool has_dep(const std::string& dep) const {
            auto found = depend_ns_.find(dep);
            return found != depend_ns_.end();
        }
        bool has_circular_dep_with(const NSInfo& other) const {
            return has_dep(other.name_) && other.has_dep(name_);
        }
        bool add_dep(const std::string& dep) {
            if (dep != name_) {
                auto rc = depend_ns_.emplace(dep);
                return rc.second;
            }
            return false;
        }
        size_t drop_dep(const std::string& dep) {
            auto count = depend_ns_.erase(dep);
            return count;
        }
        size_t drop_deps(const NSInfo& other) {
            auto count = drop_dep(other.name_);
            for (const auto& dep : other.merged_ns_) {
                count += drop_dep(dep);
            }
            return count;
        }

        void merge_with(const NSInfo& rhs) {
            assert(boost::starts_with(rhs.name_, name_ + '.'));
            assert(id_ == -1 && id_ == rhs.id_);
            recs_ += rhs.recs_;
            enums_ += rhs.enums_;
            depend_ns_.insert(rhs.depend_ns_.begin(), rhs.depend_ns_.end());
            merged_ns_.emplace(rhs.name_);
            drop_deps(*this); // (re)acquired from rhs
            drop_deps(rhs);
        }
    };
    std::map<std::string, NSInfo> namespace2id;
    for (const AvroRecord& rec : types_) {
        auto ns_found = namespace2id.find(rec.namespace_);
        if (ns_found == namespace2id.end()) {
            ns_found = namespace2id.emplace(rec.namespace_, NSInfo{}).first;
            ns_found->second.name_ = rec.namespace_;
        }
        NSInfo& ns = ns_found->second;
        const int proto_id = rec.protocolId(); // can be -1
        assert(ns.id_ == -1 || ns.id_ == proto_id);
        ns.id_ = proto_id;
        if (rec.isRecord()) {
            ++ns.recs_;
        } else if (rec.isEnum()) {
            ++ns.enums_;
        }
    }

    // Pass#2: Gather Namespace Dependencies (on other Namespaces)
    for (const AvroRecord& rec : types_) {
        NSInfo& ns = namespace2id[rec.namespace_];
        for (const auto& dep : rec.depends_) {
            for (const auto& entry : range_of(types_by_name_.equal_range(dep))) {
                const AvroRecord& dep_rec = *entry.second;
                const auto& dep_ns = dep_rec.namespace_;
                if (dep_ns == rec.namespace_) {
                    continue; // we'll deal with intro-namespace dependencies later
                }
                ns.depend_ns_.emplace(dep_rec.namespace_);
            }
        }
    }

    // Warning: this assert must be changed IF a protocol is added/removed
    assert(namespace2id.size() == 25);

    {   // Remove known circular dependencies
        auto ns1_found = namespace2id.find("Energistics.Etp.v12.Datatypes");
        if (ns1_found != namespace2id.end()) {
            auto ns2_found = namespace2id.find("Energistics.Etp.v12.Datatypes.Object");
            auto ns3_found = namespace2id.find("Energistics.Etp.v12.Datatypes.ChannelData");
            assert(ns2_found != namespace2id.end());
            assert(ns3_found != namespace2id.end());
            NSInfo& ns1 = ns1_found->second;
            const NSInfo& ns2 = ns2_found->second;
            const NSInfo& ns3 = ns3_found->second;
            assert(ns1.has_circular_dep_with(ns3));
            assert(ns2.has_circular_dep_with(ns3));
            ns1.merge_with(ns2);
            ns1.merge_with(ns3);
            //ns1.drop_dep(ns2.name_);
            //ns1.drop_dep(ns3.name_);
            namespace2id.erase(ns2_found);
            namespace2id.erase(ns3_found);

            // Warning: this assert must be changed IF a protocol is added/removed
            assert(namespace2id.size() == 23);
        }
    }

    {   // Step#4, do the topo-sort of Namespaces
        auto nspaces = namespace2id; // make a copy
        std::vector<std::vector<NSInfo>> levels;
        while (!nspaces.empty()) {
            std::vector<NSInfo>& level = levels.emplace_back();

            const size_t count_before = nspaces.size();
            for (auto it = nspaces.begin(); it != nspaces.end();) {
                NSInfo& ns = it->second;
                if (!ns.has_deps()) {
                    level.emplace_back(std::move(ns));
                    it = nspaces.erase(it);
                    continue;
                }
                ++it;
            }
            assert(level.size() == (count_before - nspaces.size()));

            if (count_before == nspaces.size()) {
                break; // no progress, i.e. circular dependencies
            }

            for (auto& [name, nspace] : nspaces) {
                for (const auto& dep_ns : level) {
                    nspace.drop_deps(dep_ns);
                }
            }
        }
        assert(3 == levels.size());
        assert(1 == levels.back().size());
        assert(nspaces.empty()); // i.e. NO circular dependencies
    }

    // Pass#1: Gather Types
    struct TYInfo {
        TYInfo(
            AvroRecord& rec
        ) :  rec_(&rec)
          , depends_(rec.depends_.begin(), rec.depends_.end())
        {
        }

        AvroRecord* rec_;
        std::set<std::string> depends_;

        bool has_deps() const {
            return !depends_.empty();
        }
        bool has_dep(const std::string& dep) const {
            auto found = depends_.find(dep);
            return found != depends_.end();
        }
        size_t drop_dep(const std::string& dep) {
            auto count = depends_.erase(dep);
            return count;
        }
        // Deterministic order for type declarations
        bool operator<(const TYInfo& rhs) const {
            const int lhs_proto_id = rec_->protocolId();
            const int rhs_proto_id = rhs.rec_->protocolId();
            if (lhs_proto_id != rhs_proto_id) {
                // Datatypes first. Then order by protocol IDs
                // This assumes Protocol namespaces sort after all
                // Datatypes* ones, which we did assert above.
                return lhs_proto_id < rhs_proto_id;
            }
            if (rec_->depend_level_ != rhs.rec_->depend_level_) {
                return rec_->depend_level_ < rhs.rec_->depend_level_;
            }
            if (rec_->type_ != rhs.rec_->type_) {
                // enums, before fixed, before records,
                // when the dependency-level is the same
                return rec_->type_ < rhs.rec_->type_;
            }
            // namespace_ then names, instead of just fullName_,
            // because Datatypes.ChannelData.* ahead of Datatypes.Any*
            if (rec_->namespace_ != rhs.rec_->namespace_) {
                return rec_->namespace_ < rhs.rec_->namespace_;
            }
            // Finally, rely on the full name.
            return rec_->name_ < rhs.rec_->name_;
        }
    };
    {
        std::map<std::string, TYInfo> types;
        for (AvroRecord& rec : types_) {
            types.emplace(rec.fullName_, rec);
        }

        std::vector<std::vector<TYInfo>> levels;
        while (!types.empty()) {
            std::vector<TYInfo>& level = levels.emplace_back();

            const size_t count_before = types.size();
            for (auto it = types.begin(); it != types.end();) {
                TYInfo& type = it->second;
                if (!type.has_deps()) {
                    type.rec_->depend_level_ = levels.size();
                    level.emplace_back(std::move(type));
                    it = types.erase(it);
                    continue;
                }
                ++it;
            }
            assert(level.size() == (count_before - types.size()));

            if (count_before == types.size()) {
                break; // no progress, i.e. circular dependencies
            }

            for (auto& [name, type] : types) {
                for (const auto& dep : level) {
                    type.drop_dep(dep.rec_->fullName_);
                }
            }
        }
        assert(9 == levels.size());
        assert(types.empty()); // i.e. NO circular dependencies
    }

    std::vector<TYInfo> types;
    for (AvroRecord& rec : types_) {
        types.emplace_back(rec);
    }
    std::sort(types.begin(), types.end());

    // Since we gathered each type's own (unformatted) JSON-def,
    // we can just concat them to have an array of type-defs Avro can digest.
    // But using types, not types_, because the former is topo-sorted with
    // additional heuristics (Datatypes before Protocols, etc...)
    std::string output_spec;
    output_spec.reserve(buffer.size());
    output_spec.append("[");
    output_spec.append(types[0].rec_->jsonDef_);
    for (size_t i = 1; i < types_.size(); ++i) {
        output_spec.append("\n,");
        output_spec.append(types[i].rec_->jsonDef_);
    }
    output_spec.append("\n]");

    return output_spec;
}

void EtpSpec::classifyMessages() {
    if (!all_req_res_pairs_.empty()) {
        return; // already done
    }

    // ETP is unfortunately not 1-to-1 for requests and responses.
    // E.g. you can have a "multi-part" 1x Store.PutDataObjects + Nx Store.Chunk
    // messages. Or a Nx GetResourcesResponse + Mx GetResourcesEdgesResponse.
    // TODO: Support such use-cases. Via std::variant<Msg1, Msg2> as req or res?

    // Special protocol messages for which we do not want an API.
    using StrPair = std::pair<std::string, std::string>;
    std::set<StrPair> msg_exceptions{
        // Special responses of any request.
        // Those two belong to Core, but can be associated to any protocol.
        { "Core", "Acknowledge" },
        { "Core", "ProtocolException" },

        // For now, ignore Chunks. They are auxiliary messages
        // to another "initial" message, mainly to allow going
        // under the max-msg-size for requests and responses.
        { "Store", "Chunk" },
        { "StoreQuery", "Chunk" },
        { "StoreNotification", "Chunk" },

        // Special additional response to GetResources, when a given
        // flag is activated in the response. Does not "replace" the
        // GetResourcesResponse, but complements it.
        { "Discovery", "GetResourcesEdgesResponse" },
    };

    // The ends-with-Response naming conventions breaks down sometimes...
    // Must pre-populate map with those convention-breaking "exceptions".
    std::map<StrPair, std::string> req2res{
        // Core(0)
        { { "Core", "RequestSession" }, "OpenSession" },
        { { "Core", "Ping" },           "Pong" },

        // ChannelStreaming(1)
        { { "ChannelStreaming", "StartStreaming" }, "ChannelMetadata" },

        // ChannelDataFrame(2)
        { { "ChannelDataFrame", "GetFrame" },       "GetFrameResponseHeader" },
      //{ { "ChannelDataFrame", "GetFrame" },       "GetFrameResponseRows" }, // x rows follow the header
        { { "ChannelDataFrame", "CancelGetFrame" }, "GetFrameResponsesRows" },

        // StoreNotification(5)
        { { "StoreNotification", "UnsubscribeNotifications" }, "SubscriptionsEnded" },

        // GrowingObjectNotification(7)
        { { "GrowingObjectNotification", "UnsubscribePartNotification" }, "PartSubscriptionEnded" },

        // ChannelSubscribe(21)
        { { "ChannelSubscribe", "CancelGetRanges" },        "GetRangesResponse" },
        { { "ChannelSubscribe", "UnsubscribeChannels" },    "SubscriptionsStopped" },

        // ChannelDataLoad(22)
        { { "ChannelDataLoad",  "CloseChannels" },  "ChannelsClosed" }, // optional response!!!
    };

    // Store::Chunk (was MANUALLY ADDED): chunks with a Protocols API (not in all_req_res_pairs_), sharing the response of the request they continue
    const std::map<StrPair, std::string> chunk2req{
        { { "Store", "Chunk" }, "PutDataObjects" },
    }; // Store::Chunk
    // "reverse" of req2res, mapping response to its request
    std::map<StrPair, std::string> res2req;
    for (const auto& entry : req2res) {
        const std::string& proto_name = entry.first.first;
        const std::string& req_name = entry.first.second;
        const std::string& res_name = entry.second;
        res2req.emplace(std::make_pair(proto_name, res_name), req_name);
    }

    const std::vector<MsgRole> req_roles{
        MsgRole::eClient,
        MsgRole::eCustomer,
        MsgRole::eConsumer,
    };
    const std::vector<MsgRole> res_roles{
        MsgRole::eServer,
        MsgRole::eStore,
        MsgRole::eProducer,
    };

    size_t total_protos = 0;
    size_t total_apis = 0;
    size_t total_msgs = 0;
    auto found = enums_by_name_.find(etp_proto_enum);
    OES_ASSERT(found != enums_by_name_.end(), return;);
    const AvroRecord& proto_enum = *found->second;
    for (size_t i = 0; i < proto_enum.enum_symbols_.size(); ++i) {
        const std::string& proto_name = proto_enum.enum_symbols_[i];
        const int proto_id = proto_enum.enum_integral_values_[i];

        auto found = msgs_by_proto_.equal_range(proto_id);
        if (found.first == found.second) {
            continue; // useless protocol, w/o any message(s)
        }

        // Gather all messages associated to this protocol into a map
        std::map<int, const AvroRecord*> proto_msg_by_id;
        std::map<std::string, const AvroRecord*> proto_msg_by_name;
        for (auto itr = found.first; itr != found.second; ++itr) {
            const AvroRecord* msg = itr->second;
            if (skipAvroRecord(*msg)) {
                continue;
            }

            proto_msg_by_name.emplace(msg->name_, msg);
            proto_msg_by_id.emplace(msg->messageTypeId(), msg);
        }
        if (proto_msg_by_name.empty()) {
            continue; // useless protocol, w/o any message(s)
        }

        std::vector<MsgPair> msg_pairs;
        {
            // First pass to associate request messages,
            // with their convention-following response message, if any
            // This ensures we are not order-dependent to avoid APIs for response messages.
            for (const auto& entry : proto_msg_by_name) {
                const std::string& req_name = entry.first;
                if (boost::ends_with(req_name, "Response")) {
                    continue; // assumed not a resquest, if ends in Response
                }

                std::string res_name = req_name + "Response";
                auto res_found = proto_msg_by_name.find(res_name);
                if (res_found != proto_msg_by_name.end()) {
                    req2res.emplace(std::make_pair(proto_name, req_name), res_name);
                    res2req.emplace(std::make_pair(proto_name, res_name), req_name);
                }
            }

            // Second pass to define APIs, i.e. messages pairs,
            // and be sure we avoid APIs for response types, thanks to 1st pass above.
            for (const auto& entry : proto_msg_by_name) {
                const AvroRecord* msg = entry.second;

                const StrPair proto_msg_key(proto_name, msg->name_);
                auto req_ex_found = msg_exceptions.find(proto_msg_key);
                if (req_ex_found != msg_exceptions.end()) {
                    continue; // skip that message, it is "special"
                }

                if (res2req.find(proto_msg_key) != res2req.end()) {
                    continue; // No API for responses
                }

                // Note that sender-role based test below overlaps with above tests,
                // and could potentially replace that. For now, keeping it "last".
                if (!msg->senderRoleIn(req_roles)) {
                    continue; // assumed not a resquest (e.g. Notification, Streaming, etc...)
                }

                const AvroRecord* res = nullptr;
                std::string expected_res = msg->name_ + "Response";
                auto ex_found = req2res.find(proto_msg_key);
                if (ex_found != req2res.end()) {
                    expected_res = ex_found->second;
                }
                auto res_found = proto_msg_by_name.find(expected_res);
                if (res_found != proto_msg_by_name.end()) {
                    res = res_found->second;
                }
                msg_pairs.emplace_back(msg, res);
            }
        }
        if (msg_pairs.empty()) {
            continue; // useless protocol, w/o any message(s)
        }

        // Protocols ordered by protocolId, instead of alphabetical
        // So do the same thing for messages inside the protocol.
        std::sort(
            msg_pairs.begin(), msg_pairs.end(),
            [](const MsgPair& lhs, const MsgPair& rhs) {
                return lhs.first->messageTypeId() < rhs.first->messageTypeId();
            }
        );

        all_req_res_pairs_.insert(all_req_res_pairs_.end(), msg_pairs.begin(), msg_pairs.end());

        // Store::Chunk (was MANUALLY ADDED): append chunk APIs after all_req_res_pairs_ is filled, so Metadata/Messages are unchanged
        for (const auto& [chunk_key, req_name] : chunk2req) {
            if (chunk_key.first != proto_name) {
                continue;
            }
            auto chunk_found = proto_msg_by_name.find(chunk_key.second);
            auto req_found = std::find_if(
                msg_pairs.begin(), msg_pairs.end(),
                [&req_name](const MsgPair& p) { return p.first->name_ == req_name; }
            );
            OES_ASSERT(chunk_found != proto_msg_by_name.end() && req_found != msg_pairs.end(), continue;);
            const MsgPair chunk_pair(chunk_found->second, req_found->second);
            chunk2req_.emplace(chunk_pair.first, req_found->first);
            msg_pairs.emplace_back(chunk_pair);
        } // Store::Chunk

        msg_pairs_by_proto_.emplace(proto_id, std::move(msg_pairs));
        proto_msg_by_id_.emplace(proto_id, std::move(proto_msg_by_id));
    }

    // order by proto then msg IDs.
    std::sort(
        all_req_res_pairs_.begin(), all_req_res_pairs_.end(),
        [](const MsgPair& lhs, const MsgPair& rhs) {
            return
                std::make_pair(lhs.first->protocolId(), lhs.first->messageTypeId()) <
                std::make_pair(rhs.first->protocolId(), rhs.first->messageTypeId())
            ;
        }
    );

    // Classify messages as request, response, etc...

    // First, the easy ones, part of known APIs
    int weird = 0;
    for (auto [req, res] : all_req_res_pairs_) {
        assert(req);
        assert(req->senderRoleIn(req_roles));
        types_[type2index_[req]].kind_ = MsgKind::eReq;

        if (res) {
            assert(res->senderRoleIn(res_roles));
            types_[type2index_[res]].kind_ = MsgKind::eRes;
        }
    }

    // Second, for the remaining ones
    for (auto& rec : types_) {
        if (!rec.isProtoMsg()) {
            continue;
        }
        if (rec.kind_ != MsgKind::eNone) {
            continue; // already classified
        }
        if (skipAvroRecord(rec)) {
            continue; // obsolete WistmlSoap stuff mostly
        }

        if (rec.protocolId() == 0 && rec.messageTypeId() >= 1000) {
            assert(
                rec.name_ == "Acknowledge" ||
                rec.name_ == "ProtocolException"
            );
            rec.kind_ = MsgKind::eAuxRes;
            continue;
        }
        if (rec.name_.find("Response") != std::string::npos) {
            assert(
                rec.name_ == "GetResourcesEdgesResponse" ||
                rec.name_ == "GetFrameResponseRows"
            );
            rec.kind_ = MsgKind::eAuxRes;
            continue;
        }

        if (rec.name_ == "Chunk") {
            // Store.Chunk is associated to a request,
            // while the other two to responses. TODO: distinguish them.
            rec.kind_ = MsgKind::eChunk;
            continue;
        }

        if (rec.isNotif()) {
            assert(rec.senderRoleIn({ MsgRole::eStore }));
            rec.kind_ = MsgKind::eNotif;
            continue;
        }

        if (rec.senderRoleIn({ MsgRole::eProducer, MsgRole::eStore })) {
            assert(
                rec.name_ == "ChannelData" ||
                rec.name_ == "TruncateChannels" ||
                rec.name_ == "PartsReplacedByRange"
            );
            rec.kind_ = MsgKind::eNotif;
            continue;
        }

        assert(false);
    }
}

void EtpSpec::generateProtocolApi(
    const std::string& proto_filename, const std::string& exp_macro
) {
    ofstream out_h;
    ofstream out_c;
    out_h.open((proto_filename + ".h").c_str());
    out_c.open((proto_filename + ".ipp").c_str());

    std::string sep(78, '=');
    sep[0] = sep[1] = '/';

    out_h << "#pragma once\n";
    out_c << "#pragma once\n";

    generatedFileCopyright(out_h);
    generatedFileCopyright(out_c);

    classifyMessages();

    Namespace file_ns;

    // Store::Chunk (was MANUALLY ADDED): chunks reuse the _res_t alias of the request they continue
    auto res_alias = [this](const AvroRecord& req) {
        auto chunk_found = chunk2req_.find(&req);
        return (chunk_found != chunk2req_.end()? chunk_found->second->name_: req.name_) + "_res_t";
    }; // Store::Chunk

    std::map<int, std::string> generated_protos_by_id;

    size_t total_protos = 0;
    size_t total_apis = 0;
    size_t total_msgs = 0;
    auto found = enums_by_name_.find(etp_proto_enum);
    OES_ASSERT(found != enums_by_name_.end(), return;);
    const AvroRecord& proto_enum = *found->second;
    for (size_t i = 0; i < proto_enum.enum_symbols_.size(); ++i) {
        const std::string& proto_name = proto_enum.enum_symbols_[i];
        const int proto_id = proto_enum.enum_integral_values_[i];

        auto found = msg_pairs_by_proto_.find(proto_id);
        if (found == msg_pairs_by_proto_.end()) {
            continue; // useless protocol, w/o any message(s)
        }
        const MsgPairs& msg_pairs = found->second;

        Namespace curr_ns(msg_pairs[0].first->namespace_);

        if (file_ns.empty()) {
            // Each Protocol is in its own namespace.
            // That's inconvenient and verbose. "Flatten"
            // all protocols into the parent "...v12.Protocol" NS.
            Namespace proto_ns = curr_ns.parent();
            file_ns.transitionTo(out_h, proto_ns);
            file_ns.transitionTo(out_c, proto_ns);
            file_ns = proto_ns;
        }

        out_h << "struct " << exp_macro << " I" << proto_name << " : IProtocol {\n";
        out_h << "    enum { protocolId = " << proto_id << " };\n";

        for (const MsgPair& msg_pair : msg_pairs) {
            const AvroRecord& req = *msg_pair.first;
            const AvroRecord* res = msg_pair.second;
            out_h << '\n';
            out_h << "    using " << req.name_ << "_req_t = "
                << file_ns.relativeTypename(req.namespace_, req.name_) << ";\n";
            if (res && chunk2req_.find(&req) == chunk2req_.end()) { // Store::Chunk: no Chunk_res_t alias
                out_h << "    using " << req.name_ << "_res_t = "
                    << file_ns.relativeTypename(res->namespace_, res->name_) << ";\n";
            }
            // TODO: Pass session information?
            out_h << "    virtual void " << req.name_
                    << "( // messageTypeId " << req.messageTypeId() << "\n        "
                    << "IRequest& ireq, " << req.name_ << "_req_t req,\n        ";
            if (res) {
                out_h << "EtpResponseHandler<" << res_alias(req) << "> process_cb" // Store::Chunk: res_alias()
                    << " // messageTypeId " << res->messageTypeId() << "\n";
            } else {
                out_h << "EtpCompleteHandler done_cb\n";
            }
            out_h << "    ) = 0;\n";
        }

        // TODO: Investigate using std::variant instead, for encoding of messages.
        //       Faster: See that virtual or std::function: https://www.youtube.com/watch?v=gKbORJtnVu8
        out_h << R"C++(
public: // IProtocol interface
    const char* messageTypeName(int messageType) const final override;
    int responseMessageType(int requestMessageType) const final override;
    void dispatchRequest(
        IRequest& ireq, EtpWrappedResponseHandler res_handler
    ) final override;

public: // Utilities
    static const char* protocolName();
    static const char* messageName(int messageType);

    static std::unique_ptr<I)C++" << proto_name << R"C++(> makeClientImpl(
        WrappedMessageSenderVoid void_sender,
        WrappedMessageSenderResp resp_sender
    );
)C++";

        out_h << "\nprotected:\n";
        out_h << "    I" << proto_name << "();\n";
        out_h << "};\n" << std::endl;

        std::ostringstream message_type_name_cases;
        assert(proto_msg_by_id_.find(proto_id) != proto_msg_by_id_.end());
        const auto& proto_msg_by_id = proto_msg_by_id_[proto_id];
        for (const auto& entry : proto_msg_by_id) {
            if (entry.first >= 1000) {
                continue; // special "multi-protocol" messages
            }
            // can have "holes" between IDs. Fix?
            const AvroRecord* rec = entry.second;
            message_type_name_cases << fmt::format(
                "    case /*{2}*/{0}::{1}::info.type_.type_: return \"{1}({2})\";\n",
                proto_name, rec->name_, entry.first
            );
        }

        // Making assumptions with namespaces below a bit... Very ad-hoc.
        out_c << sep << fmt::format(R"C++(

I{0}::I{0}(
) : IProtocol(Datatypes::Protocol::e{0}, "{0}")
{{
}}

const char* I{0}::protocolName() {{
    return "{0}({1})";
}}

const char* I{0}::messageName(int messageType) {{
    switch (messageType) {{
{2}    }}
    return nullptr;
}}

const char* I{0}::messageTypeName(int messageType) const {{
    return messageName(messageType);
}}

)C++", proto_name, proto_id, message_type_name_cases.str());

        // responseMessageType() definition
        out_c << "int I" << proto_name << "::responseMessageType(int requestMessageType) const {\n";
        out_c << "    switch (requestMessageType) {\n";
        for (const MsgPair& msg_pair : msg_pairs) {
            const AvroRecord& req = *msg_pair.first;
            const AvroRecord* res = msg_pair.second;
            out_c << "    case " << req.name_ << "_req_t::info.type_.type_:"
                << " // " << req.messageTypeId() << "\n";
            if (res) {
                out_c << "        return " << res_alias(req) << "::info.type_.type_;" // Store::Chunk: res_alias()
                    << " // " << res->messageTypeId() << "\n";
            } else {
                out_c << "        return 0; // no response message\n";
            }
        }
        out_c << "    }\n";
        out_c << "    return -1; // unknown request\n";
        out_c << "}\n\n";

        // dispatchRequest() definition
        out_c << "void I" << proto_name << R"C++(::dispatchRequest(
    IRequest& ireq, EtpWrappedResponseHandler wres_handler
) {
    const auto& req_hdr = ireq.header();
    switch (req_hdr.m_messageType) {
)C++";
        for (const MsgPair& msg_pair : msg_pairs) {
            const AvroRecord& req = *msg_pair.first;
            const AvroRecord* res = msg_pair.second;
            out_c << "\n";
            out_c << "    case " << req.name_ << "_req_t::info.type_.type_: {"
                << " // " << req.messageTypeId() << "\n";
            out_c << "        auto p_body = ireq.takeBody();\n";
            out_c << "        assert(dynamic_cast<" << req.name_ << "_req_t*>(p_body.get()));\n";
            out_c << "        auto* body = static_cast<" << req.name_ << "_req_t*>(p_body.get());\n";
            out_c << "        " << req.name_ << "(\n";
            out_c << "            ireq, std::move(*body),\n";
            if (res) {
                out_c << "            unwrapHandler<" << res_alias(req) << ">(std::move(wres_handler))\n"; // Store::Chunk: res_alias()
            } else {
                out_c << "            unwrapHandlerVoid(std::move(wres_handler))\n";
            }
            out_c << "        );\n";
            out_c << "        return;\n";
            out_c << "    }\n";
        }
        out_c << R"C++(
    } // switch

    throw std::runtime_error("Unknown message");
}

)C++";

        // makeClientImpl() definition
        out_c << "std::unique_ptr<I" << proto_name << "> I" << proto_name << R"C++(::makeClientImpl(
    WrappedMessageSenderVoid void_sender,
    WrappedMessageSenderResp resp_sender
) {
    struct ClientImpl : I)C++" << proto_name << R"C++(, ClientProtocolImpl {
        using ClientProtocolImpl::ClientProtocolImpl;
)C++";
        for (const MsgPair& msg_pair : msg_pairs) {
            const AvroRecord& req = *msg_pair.first;
            const AvroRecord* res = msg_pair.second;
            const int proto_id = req.protocolId();
            const int req_id = req.messageTypeId();
            const int res_id = res? res->messageTypeId(): -1;
            out_c << "\n";
            out_c << "        void " << req.name_ << "(\n";
            out_c << "            IRequest& ireq, " << req.name_ << "_req_t req, // " << proto_id << "." << req_id << "\n";
            if (res) {
                out_c << "            EtpResponseHandler<" << res_alias(req) << "> handler_cb // " << proto_id << "." << res_id << "\n"; // Store::Chunk: res_alias()
            } else {
                out_c << "            EtpCompleteHandler handler_cb\n";
            }
            out_c << "        ) override final {\n";
            out_c << "            send(ireq, std::move(req), std::move(handler_cb));\n";
            out_c << "        }\n";
        }
        out_c << R"C++(    };
    return std::make_unique<ClientImpl>(std::move(void_sender), std::move(resp_sender));
}

)C++";

        const size_t proto_apis = msg_pairs.size();
        const size_t proto_msgs = proto_msg_by_id.size();
        fmt::print(
            "{:>26}({:2}) has {:2} APIs, {:3} messages.\n",
            proto_name, proto_id, proto_apis, proto_msgs
        );
        total_apis += proto_apis;
        total_msgs += proto_msgs;
        ++total_protos;

        generated_protos_by_id.emplace(proto_id, proto_name);
    }

    fmt::print(
        "\n{:>34} {:2} APIs, {:3} messages.\n",
        fmt::format("TOTAL: {:2} protocols,", total_protos),
        total_apis, total_msgs
    );

    out_c << sep << "\n\n";

    file_ns.close(out_h);
    file_ns.close(out_c);
}

void EtpSpec::generateAvroSpec(
    const std::string& spec_filename,
    const std::string& compressed, size_t uncompressed_size
) {
    ofstream out_ipp((spec_filename + ".ipp").c_str());
    out_ipp << "#pragma once\n";
    generatedFileCopyright(out_ipp);

    Namespace file_ns;

    Namespace spec_ns("Energistics.Etp.v12.AvroSchema");
    file_ns.transitionTo(out_ipp, spec_ns);
    file_ns = spec_ns;

    const size_t zsize = compressed.size();
    out_ipp << "constexpr unsigned usize = " << uncompressed_size << ";\n";
    out_ipp << "constexpr unsigned char jsonz[] {";
    fmt::print(out_ipp, " // {} bytes ({:.1f}x)\n", zsize, 1. * uncompressed_size/zsize);
    unsigned i = 0;
    for (char c : compressed) {
        unsigned char uc = c;
        fmt::print(out_ipp, "0x{:02x},", uc);
        if (++i == 16) {
            out_ipp << '\n';
            i = 0;
        }
    }
    if (i != 0) {
        out_ipp << '\n';
    }
    out_ipp << "};\n\n";

    file_ns.close(out_ipp);
}

void EtpSpec::generateDescribe(const std::string& desc_filename) {
    ofstream out_h((desc_filename + ".h").c_str());
    out_h << "#pragma once\n";
    generatedFileCopyright(out_h);

    Namespace file_ns;

    for (const auto& [qname, p_enum_rec] : enums_by_name_) {
        assert(p_enum_rec);

        if (skipAvroRecord(*p_enum_rec)) {
            continue;
        }

        Namespace enum_ns(p_enum_rec->namespace_);
        file_ns.transitionTo(out_h, enum_ns);
        file_ns = enum_ns;

        out_h << "// " << qname << '\n';
        out_h << "BOOST_DESCRIBE_ENUM(\n    " << p_enum_rec->name_;
        for (const std::string& enumerator : p_enum_rec->enum_symbols_) {
            out_h << "\n    , " << enumNameOf(enumerator);
        }
        out_h << "\n)\n\n";
    }

    for (const auto& [qname, p_type_rec] : types_by_name_) {
        assert(p_type_rec);

        if (enums_by_name_.find(qname) != enums_by_name_.end()) {
            continue; // skip enums, handled above already
        }

        if (skipAvroRecord(*p_type_rec)) {
            continue;
        }

        Namespace enum_ns(p_type_rec->namespace_);
        file_ns.transitionTo(out_h, enum_ns);
        file_ns = enum_ns;

        bool first = true;
        out_h << "// " << qname << '\n';
        out_h << "BOOST_DESCRIBE_STRUCT(\n    " << p_type_rec->name_ << ", (),";
        if (p_type_rec->fields_.empty()) {
            out_h << "\n    () // No state\n)\n\n";
            continue;
        }
        for (const AvroField& field: p_type_rec->fields_) {
            out_h << "\n    " << (first? '(': ',') << " " << fieldNameOf(field.name_);
            first = false;
        }
        out_h << "\n    )\n)\n\n";
    }

    file_ns.close(out_h);
}

void EtpSpec::generateMetadataApi(const std::string& meta_filename) {
    ofstream out_c((meta_filename + ".ipp").c_str());
    out_c << "#pragma once\n";
    generatedFileCopyright(out_c);

    Namespace proto_ns(etp_proto_ns_prefix);
    Namespace file_ns = proto_ns.parent();
    file_ns.open(out_c);

    out_c << boost::trim_copy<std::string>(R"C++(
const std::map<int, const ProtocolInfo>& protocols() {
    static const std::map<int, const ProtocolInfo> protocols__{
)C++");

    auto found = enums_by_name_.find(etp_proto_enum);
    OES_ASSERT(found != enums_by_name_.end(), return;);
    const AvroRecord& proto_enum = *found->second;
    for (size_t i = 0; i < proto_enum.enum_symbols_.size(); ++i) {
        const std::string& proto_name = proto_enum.enum_symbols_[i];
        const int proto_id = proto_enum.enum_integral_values_[i];

        auto found = msgs_by_proto_.equal_range(proto_id);
        if (found.first == found.second) {
            continue; // useless protocol, w/o any message(s)
        }

        // Gather all messages associated to this protocol into a map
        int msg_count = 0;
        for (auto itr = found.first; itr != found.second; ++itr) {
            const AvroRecord* msg = itr->second;
            if (skipAvroRecord(*msg)) {
                continue;
            }
            ++msg_count;
        }
        if (msg_count == 0) {
            continue; // useless protocol, w/o any message(s)
        }
        out_c << fmt::format(
            R"C++(
        {{ {0}, {{ {0}, "{1}" }} }},)C++",
            proto_id, proto_name
        );
    }

    out_c << boost::trim_right_copy<std::string>(R"C++(
    };
    return protocols__;
}

const std::map<std::pair<int, int>, const MessageInfo>& messages() {
    static const std::map<std::pair<int, int>, const MessageInfo> messages__{
)C++");

    for (size_t i = 0; i < proto_enum.enum_symbols_.size(); ++i) {
        const int proto_id = proto_enum.enum_integral_values_[i];

        auto found = msgs_by_proto_.equal_range(proto_id);
        if (found.first == found.second) {
            continue; // useless protocol, w/o any message(s)
        }

        // Gather all messages associated to this protocol into a map
        std::map<int, const AvroRecord*> proto_msg_by_id;
        for (auto itr = found.first; itr != found.second; ++itr) {
            const AvroRecord* msg = itr->second;
            if (skipAvroRecord(*msg)) {
                continue;
            }
            proto_msg_by_id.emplace(msg->messageTypeId(), msg);
        }
        if (proto_msg_by_id.empty()) {
            continue; // useless protocol, w/o any message(s)
        }
        // Print off-map rather than above, to be deterministic/ordered
        for (const auto& entry : proto_msg_by_id) {
            int msg_id = entry.first;
            const AvroRecord& msg = *entry.second;
            out_c << fmt::format(
                R"C++(
        {{ {{ {0}, {1} }}, {{ {0}, {1}, {2}, "{3}", "{4}" }} }},)C++",
                proto_id, msg_id, msg.multiPart_, msg.name_, msg.namespace_
            );
        }
    }

    out_c << R"C++(
    };
    return messages__;
}

const std::map<std::pair<int, int>, std::pair<int, int>>& apis() {
    static const std::map<std::pair<int, int>, std::pair<int, int>>& apis__{)C++";

    for (const auto& api_pairs : all_req_res_pairs_) {
        const AvroRecord* req = api_pairs.first;
        assert(req);
        const AvroRecord* res = api_pairs.second; // can be null
        out_c << fmt::format(
            R"C++(
        {{ {{ {}, {} }}, {{ {}, {} }} }},)C++",
            req->protocolId(), req->messageTypeId(),
            (res? res->protocolId(): -1), (res? res->messageTypeId(): -1)
        );
    }

    out_c << R"C++(
    };
    return apis__;
}

avro::ValidSchema schemaOf(int protocolId, int messageTypeId) {
    switch (protocolId) {
)C++";

    Namespace proto_enum_ns(proto_enum.namespace_);

    for (size_t i = 0; i < proto_enum.enum_symbols_.size(); ++i) {
        const int proto_id = proto_enum.enum_integral_values_[i];

        auto found = msgs_by_proto_.equal_range(proto_id);
        if (found.first == found.second) {
            continue; // useless protocol, w/o any message(s)
        }

        // Gather all messages associated to this protocol into a map
        std::map<int, const AvroRecord*> proto_msg_by_id;
        for (auto itr = found.first; itr != found.second; ++itr) {
            const AvroRecord* msg = itr->second;
            if (skipAvroRecord(*msg)) {
                continue;
            }
            proto_msg_by_id.emplace(msg->messageTypeId(), msg);
        }
        if (proto_msg_by_id.empty()) {
            continue; // useless protocol, w/o any message(s)
        }

        const std::string& proto_name = proto_enum.enum_symbols_[i];
        std::string proto_enum_name = file_ns.relativeTypename(
            proto_enum.namespace_, "Protocol::e" + proto_name
        );
        out_c << fmt::format(
            R"C++(
    case int({}): // {}
        switch (messageTypeId) {{)C++",
            proto_enum_name, proto_id
        );

        // Print off-map rather than above, to be deterministic/ordered
        for (const auto& entry : proto_msg_by_id) {
            int msg_id = entry.first;
            const AvroRecord& msg = *entry.second;
            std::string msg_enum_name = file_ns.relativeTypename(
                msg.namespace_, msg.name_
            );
            out_c << fmt::format(
                R"C++(
        case {0}::info.type_.type_: // {1}
            return {0}::schema();)C++",
                msg_enum_name, msg_id
            );
        }

        out_c << R"C++(
        default:
            break;
        }
        break;
)C++";
    }

//    out_c << R"C++(
//    case Datatypes::eCore:
//        switch (messageTypeId) {
//        case Protocol::Core::RequestSession::info.type_.type_:
//            return Protocol::Core::RequestSession::schema();
//        default:
//            break;
//        }
//)C++";
    out_c << R"C++(
    default:
        break;
    }
    return avro::ValidSchema(); // invalid/empty schema
}

bool recodeMessage(int protocolId, int messageTypeId, avro::Decoder& dec, avro::Encoder& enc) {
    switch (protocolId) {
)C++";

    for (size_t i = 0; i < proto_enum.enum_symbols_.size(); ++i) {
        const int proto_id = proto_enum.enum_integral_values_[i];

        auto found = msgs_by_proto_.equal_range(proto_id);
        if (found.first == found.second) {
            continue; // useless protocol, w/o any message(s)
        }

        // Gather all messages associated to this protocol into a map
        std::map<int, const AvroRecord*> proto_msg_by_id;
        for (auto itr = found.first; itr != found.second; ++itr) {
            const AvroRecord* msg = itr->second;
            if (skipAvroRecord(*msg)) {
                continue;
            }
            proto_msg_by_id.emplace(msg->messageTypeId(), msg);
        }
        if (proto_msg_by_id.empty()) {
            continue; // useless protocol, w/o any message(s)
        }

        const std::string& proto_name = proto_enum.enum_symbols_[i];
        std::string proto_enum_name = file_ns.relativeTypename(
            proto_enum.namespace_, "Protocol::e" + proto_name
        );
        out_c << fmt::format(
            R"C++(
    case int({}): // {}
        switch (messageTypeId) {{)C++",
            proto_enum_name, proto_id
        );

        // Print off-map rather than above, to be deterministic/ordered
        for (const auto& entry : proto_msg_by_id) {
            int msg_id = entry.first;
            const AvroRecord& msg = *entry.second;
            std::string msg_enum_name = file_ns.relativeTypename(
                msg.namespace_, msg.name_
            );
            out_c << fmt::format(
                R"C++(
        case {0}::info.type_.type_: // {1}
            return recode<{0}>(dec, enc);)C++",
                msg_enum_name, msg_id
            );
        }

        out_c << R"C++(
        default:
            break;
        }
        break;
)C++";
    }

    out_c << R"C++(
    default:
        break;
    }
    return false;
}

)C++";

    file_ns.close(out_c);
}

void EtpSpec::generateMsgVariant(std::ostream& os) {
    // First, we need to fwd-declare all messages
    // Which require to be in their own namespace too.
    Namespace file_ns;

    for (const auto& entry : proto_msg_by_id_) {
        const int proto_id = entry.first;
        for (const auto& msg_entry : entry.second) {
            const int type_id = msg_entry.first;
            const AvroRecord& msg = *msg_entry.second;
            const Namespace msg_ns(msg.namespace_);
            file_ns.transitionTo(os, msg_ns);
            file_ns = msg_ns;

            os << "struct " << msg.name_ << ";\n";
        }
        os << '\n';
    }

    const Namespace variant_ns("oes::common::etp12");
    file_ns.transitionTo(os, variant_ns);
    file_ns = variant_ns;

    bool first = true;
    os << "using MsgVariantImpl = std::variant<";
    for (const auto& entry : proto_msg_by_id_) {
        const int proto_id = entry.first;
        for (const auto& msg_entry : entry.second) {
            const int type_id = msg_entry.first;
            const AvroRecord& msg = *msg_entry.second;
            std::string msg_name = file_ns.relativeTypename(
                msg.namespace_, msg.name_
            );
            if (!first) {
                os << ',';
            } else {
                first = false;
            }
            os << "\n    " << msg_name << '*';
        }
    }
    os << R"C++(
>;

struct MsgVariant : MsgVariantImpl {
    using MsgVariantImpl::MsgVariantImpl;
};

)C++";
    file_ns.close(os);
}

void EtpSpec::generateReqVariant(const Namespace& ns, std::ostream& os) {
    std::vector<std::string> req_types{
        "std::monostate" // the variant is empty by default
    };

    // Gather the (Request) types we want in the variant
    for (const auto& entry : proto_msg_by_id_) {
        const int proto_id = entry.first;
        for (const auto& msg_entry : entry.second) {
            const int type_id = msg_entry.first;
            const AvroRecord& msg = *msg_entry.second;
            if (msg.msgKind() == "Request" ||
                msg.msgKind() == "Chunk"
            ) {
                std::string req_type = ns.relativeTypename(
                    msg.namespace_, msg.name_
                );
                req_types.emplace_back(req_type);
            }
        }
    }

    // Format the variant
    assert(req_types.size() > 2);
    fmt::print(
        os,
        "using ReqVariant = std::variant<\n    {}\n>;\n\n",
        boost::join(req_types, ",\n    ")
    );
}

void EtpSpec::generateMsgInfoLookup(const Namespace& ns, std::ostream& os) {
    os << R"C++(constexpr const MsgInfo* MsgInfo::lookup(int proto, int type) {
    switch (proto) {
)C++";

    auto found = enums_by_name_.find(etp_proto_enum);
    OES_ASSERT(found != enums_by_name_.end(), return;);
    const AvroRecord& proto_enum = *found->second;

    Namespace proto_enum_ns(proto_enum.namespace_);

    for (size_t i = 0; i < proto_enum.enum_symbols_.size(); ++i) {
        const int proto_id = proto_enum.enum_integral_values_[i];

        auto found = msgs_by_proto_.equal_range(proto_id);
        if (found.first == found.second) {
            continue; // useless protocol, w/o any message(s)
        }

        // Gather all messages associated to this protocol into a map
        std::map<int, const AvroRecord*> proto_msg_by_id;
        for (auto itr = found.first; itr != found.second; ++itr) {
            const AvroRecord* msg = itr->second;
            if (skipAvroRecord(*msg)) {
                continue;
            }
            proto_msg_by_id.emplace(msg->messageTypeId(), msg);
        }
        if (proto_msg_by_id.empty()) {
            continue; // useless protocol, w/o any message(s)
        }

        const std::string& proto_name = proto_enum.enum_symbols_[i];
        std::string proto_enum_name = ns.relativeTypename(
            proto_enum.namespace_, proto_enum.name_ + "::e" + proto_name
        );
        os << fmt::format(
            R"C++(
    case int({}): // {}
        switch (type) {{)C++",
            proto_enum_name, proto_id
        );

        // Print off-map rather than above, to be deterministic/ordered
        for (const auto& entry : proto_msg_by_id) {
            int msg_id = entry.first;
            const AvroRecord& msg = *entry.second;
            std::string msg_enum_name = ns.relativeTypename(
                msg.namespace_, msg.name_
            );
            os << fmt::format(
                R"C++(
        case {0}::info.type_.type_: return // {1}
            &{0}::info;)C++",
                msg_enum_name, msg_id
            );
        }

        os << R"C++(
        default:
            break;
        }
        break;
)C++";
    }

    os << R"C++(
    default:
        break;
    }
    return nullptr; // not found
}

)C++";
}

} // namespace

void oes_eml_etp12_codegen(
    const std::string& etp12_avpr,
    const std::string& output_dir
) {
    if (etp12_avpr.empty()) {
        throw std::runtime_error("Invalid --input: empty");
    }
    if (output_dir.empty()) {
        throw std::runtime_error("Invalid --output: empty");
    }

    string outf = output_dir + "/Messages.i";
    string inf = etp12_avpr;
    string exp_macro = "OES_COMMON_EXPORT";
    string outp = output_dir + "/Protocols.i";
    string outm = output_dir + "/Metadata.i";
    // string outd = output_dir + "/Describe.i";
    string outs = output_dir + "/AvroSpec.i";
    string target = "EML";

    ValidSchema schema;

    EtpSpec etp;

    std::cout << "Processing ETP Spec from " << inf << std::endl;
    std::string schema_text = etp.parse(inf);
    if (schema_text.empty()) {
        throw std::runtime_error("No Avro types found");
    }
    schema = avro::compileJsonSchemaFromString(schema_text);

    const auto zcompressor = oes::common::ZLibCompressor.with(eOES_EML_Z_SMALL);
    std::string schema_ztext;
    if (!zcompressor.deflate(schema_text, schema_ztext)) {
        throw std::runtime_error("Cannot ZLIB compress Avro spec");
    }

    etp.generateAvroSpec(outs, schema_ztext, schema_text.size());

    etp.classifyMessages();
    etp.generateProtocolApi(outp, exp_macro);
    etp.generateMetadataApi(outm);
    // etp.generateDescribe(outd);

    ofstream out_h  ((outf + ".h").c_str());
    ofstream out_hpp((outf + ".hpp").c_str());
    ofstream out_cpp((outf + ".ipp").c_str());
    CodeGen gen(out_h, out_hpp, out_cpp, inf, outf, exp_macro);
    gen.generate(schema, etp);
}
#include <oes/core/utils/config_leave_3rdparty.h>


int main(int argc, char** argv)
{
    // Example: -i etp-1.2.avpr -o codegen --chdir $(BASEDIR)/src/lib/oes/common/etp12

    po::options_description desc("Allowed options");
    desc.add_options()
        ("help,h", "produce help message")
        ("include-prefix,p", po::value<string>()->default_value("avro"),
            "prefix for include headers, - for none, default: avro")
        ("no-union-typedef,U", "do not generate typedefs for unions in records")
        ("chdir", po::value<string>(), "Changes current working directory")
        ("input,i", po::value<string>(), "input file")
        ("output,o", po::value<string>(), "output files basename to generate")
        ("export-macro,e", po::value<string>(), "Class/struct export macro for Windows")
        ("export-header,E", po::value<string>(), "Header file for export-macro, if any")
        ("include-guard,g", po::value<string>(), "Explicit include-guard");

    po::variables_map vm;
    try {
        po::store(po::parse_command_line(argc, argv, desc), vm);
        po::notify(vm);
    } catch (const std::exception& ex) {
        std::cerr << "Error: Invalid comment line: " << ex.what() << std::endl;
        return 1;
    }

    const bool do_help = vm.count("help");

    // Allow to specify all paths relative to a different directory
    string new_cwd = vm.count("chdir")? vm["chdir"].as<string>(): string();
    if (!new_cwd.empty()) {
        int rc = 0;
#ifndef _WIN32
        rc = chdir(new_cwd.c_str());
#else
        rc = _chdir(new_cwd.c_str());
#endif
        if (rc != 0) {
            std::cerr << "Error: Cannot change directory to: " << new_cwd << std::endl;
            return 1;
        }
    }

    if (do_help || vm.count("input") == 0 || vm.count("output") == 0) {
        std::cout << desc << std::endl;
        return 1;
    }

    string outf = vm.count("output") > 0 ? vm["output"].as<string>() : string();
    string inf = vm.count("input") > 0 ? vm["input"].as<string>() : string();
    string exp_macro = vm.count("export-macro") > 0 ? vm["export-macro"].as<string>() : string();
    string exp_hfile = vm.count("export-header") > 0 ? vm["export-header"].as<string>() : string();
    string inc_guard = vm.count("include-guard") > 0 ? vm["include-guard"].as<string>() : string();
    string incPrefix = vm[INCLUDE_PREFIX].as<string>();
    string target = vm.count("target") > 0 ? vm["target"].as<string>() : "DX";
    try {
        oes_eml_etp12_codegen(inf, outf);
        return 0;
    } catch (std::exception& ex) {
        std::cerr << "Error: EML ETP 1.2 CodeGen failed: " << ex.what() << std::endl;
        return 1;
    }
}