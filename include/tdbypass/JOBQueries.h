#pragma once

/** The JOB groups with at most 16 predicates, combined as by Kim and Madden [SIGMOD 2024], with cardinalities,
  * selectivities and filter costs measured on IMDB in DuckDB. */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

#include <tdbypass/Query.h>

namespace tdbypass
{

struct JOBPredicate
{
    const char * name;
    std::vector<int> relations;
    double selectivity;
    double cost;
    std::vector<int> columns;
    int equivalence;
    int left;
    int right;
};

/// The selectivity of every subset of the columns, by mask.
struct JOBClass
{
    std::vector<int> equalities;
    std::vector<double> selectivity;
};

struct JOBImplication
{
    std::vector<int> premises;
    int equality;
};

struct JOBRelation
{
    const char * alias;
    const char * table;
    double cardinality;
    int attributes;
};

struct JOBGroup
{
    int group;
    std::vector<JOBRelation> relations;
    std::vector<const char *> columns;
    std::vector<int> column_relations;
    std::vector<JOBPredicate> predicates;
    std::vector<int> conjuncts;
    std::vector<std::vector<int>> clauses;
    std::vector<int> projected;
    std::vector<JOBClass> classes;
    std::vector<JOBImplication> implications;
    std::vector<int> or_joins;
};

/// FilterOrs replaces the first two filters of each conjunction by their OR, JoinOr two join predicates.
enum class JOBVariant
{
    AsWritten,
    FilterOrs,
    JoinOr
};

inline const std::vector<JOBGroup> & getJOBGroups()
{
    static const std::vector<JOBGroup> groups{
        {1,
         {{"ct", "company_type", 4, 2},
          {"it", "info_type", 113, 2},
          {"mc", "movie_companies", 2609129, 5},
          {"mi_idx", "movie_info_idx", 1380035, 5},
          {"t", "title", 2528312, 12}},
         {"ct.id",
          "mc.company_type_id",
          "t.id",
          "mc.movie_id",
          "mi_idx.movie_id",
          "it.id",
          "mi_idx.info_type_id",
          "ct.kind",
          "mc.note",
          "it.info",
          "t.production_year"},
         {0, 2, 4, 2, 3, 1, 3, 0, 2, 1, 4},
         {
             {R"JOB(ct.id = mc.company_type_id)JOB", {0, 2}, 0.25, 1.0, {0, 1}, -1, -1, -1},
             {R"JOB(t.id = mc.movie_id)JOB", {4, 2}, 3.955208059764776e-07, 1.0, {2, 3}, 0, 2, 0},
             {R"JOB(t.id = mi_idx.movie_id)JOB", {4, 3}, 3.955208059764776e-07, 1.0, {2, 4}, 0, 2, 1},
             {R"JOB(mc.movie_id = mi_idx.movie_id)JOB", {2, 3}, 1.131193950919584e-06, 1.0, {3, 4}, 0, 0, 1},
             {R"JOB(it.id = mi_idx.info_type_id)JOB", {1, 3}, 0.008849557522123894, 1.0, {5, 6}, -1, -1, -1},
             {R"JOB(ct.kind = 'production companies')JOB", {0}, 0.25, 6.574, {7}, -1, -1, -1},
             {R"JOB(mc.note NOT LIKE '%(as Metro-Goldwyn-Mayer Pictures)%')JOB", {2}, 0.5124652709774028, 17.413, {8}, -1, -1, -1},
             {R"JOB(it.info = 'top 250 rank')JOB", {1}, 0.008849557522123894, 1.043, {9}, -1, -1, -1},
             {R"JOB((mc.note LIKE '%(co-production)%' OR mc.note LIKE '%(presents)%'))JOB",
              {2},
              0.011089907781485699,
              52.574,
              {8},
              -1,
              -1,
              -1},
             {R"JOB(it.info = 'bottom 10 rank')JOB", {1}, 0.008849557522123894, 1.333, {9}, -1, -1, -1},
             {R"JOB(t.production_year BETWEEN 2005 AND 2010)JOB", {4}, 0.2832953369679059, 3.069, {10}, -1, -1, -1},
             {R"JOB((mc.note LIKE '%(co-production)%'))JOB", {2}, 0.006828332366854993, 29.703, {8}, -1, -1, -1},
             {R"JOB(t.production_year >2010)JOB", {4}, 0.15491205199358307, 6.82, {10}, -1, -1, -1},
             {R"JOB(t.production_year >2000)JOB", {4}, 0.5463934039786229, 2.084, {10}, -1, -1, -1},
         },
         {0, 1, 2, 3, 4, 5, 6},
         {{7, 8}, {9, 10}, {7, 11, 12}, {9, 13}},
         {2, 4},
         {
             {{1, 2, 3}, {1.0, 1.0, 1.0, 1.131193950919584e-06, 1.0, 3.955208059764776e-07, 3.955208059764776e-07, 4.4741074318342983e-13}},
         },
         {
             {{2, 3}, 1},
             {{1, 3}, 2},
             {{1, 2}, 3},
         },
         {0, 4}},
        {2,
         {{"cn", "company_name", 234997, 7},
          {"k", "keyword", 134170, 3},
          {"mc", "movie_companies", 2609129, 5},
          {"mk", "movie_keyword", 4523930, 3},
          {"t", "title", 2528312, 12}},
         {"cn.id", "mc.company_id", "mc.movie_id", "t.id", "mk.movie_id", "mk.keyword_id", "k.id", "k.keyword", "cn.country_code"},
         {0, 2, 2, 4, 3, 3, 1, 1, 0},
         {
             {R"JOB(cn.id = mc.company_id)JOB", {0, 2}, 4.255373472852845e-06, 1.0, {0, 1}, -1, -1, -1},
             {R"JOB(mc.movie_id = t.id)JOB", {2, 4}, 3.955208059764776e-07, 1.0, {2, 3}, 0, 0, 2},
             {R"JOB(t.id = mk.movie_id)JOB", {4, 3}, 3.955208059764776e-07, 1.0, {3, 4}, 0, 2, 1},
             {R"JOB(mk.keyword_id = k.id)JOB", {3, 1}, 7.453230975627935e-06, 1.0, {5, 6}, -1, -1, -1},
             {R"JOB(mc.movie_id = mk.movie_id)JOB", {2, 3}, 2.9536652615568914e-06, 1.0, {2, 4}, 0, 0, 1},
             {R"JOB(k.keyword ='character-name-in-title')JOB", {1}, 7.453230975627935e-06, 0.748, {7}, -1, -1, -1},
             {R"JOB(cn.country_code ='[de]')JOB", {0}, 0.04159627569713656, 1.29, {8}, -1, -1, -1},
             {R"JOB(cn.country_code ='[nl]')JOB", {0}, 0.009957573926475657, 1.237, {8}, -1, -1, -1},
             {R"JOB(cn.country_code ='[sm]')JOB", {0}, 4.255373472852845e-06, 1.056, {8}, -1, -1, -1},
             {R"JOB(cn.country_code ='[us]')JOB", {0}, 0.3610386515572539, 2.756, {8}, -1, -1, -1},
         },
         {0, 1, 2, 3, 4, 5},
         {{6}, {7}, {8}, {9}},
         {4},
         {
             {{1, 2, 4},
              {1.0, 1.0, 1.0, 2.9536652615568914e-06, 1.0, 3.955208059764776e-07, 3.955208059764776e-07, 1.1682360648357052e-12}},
         },
         {
             {{2, 4}, 1},
             {{1, 4}, 2},
             {{1, 2}, 4},
         },
         {0, 3}},
        {3,
         {{"k", "keyword", 134170, 3}, {"mi", "movie_info", 14835720, 5}, {"mk", "movie_keyword", 4523930, 3}, {"t", "title", 2528312, 12}},
         {"t.id", "mi.movie_id", "mk.movie_id", "k.id", "mk.keyword_id", "k.keyword", "mi.info", "t.production_year"},
         {3, 1, 2, 0, 2, 0, 1, 3},
         {
             {R"JOB(t.id = mi.movie_id)JOB", {3, 1}, 3.955208059764776e-07, 1.0, {0, 1}, 0, 2, 0},
             {R"JOB(t.id = mk.movie_id)JOB", {3, 2}, 3.955208059764776e-07, 1.0, {0, 2}, 0, 2, 1},
             {R"JOB(mk.movie_id = mi.movie_id)JOB", {2, 1}, 3.507677202504587e-06, 1.0, {2, 1}, 0, 1, 0},
             {R"JOB(k.id = mk.keyword_id)JOB", {0, 2}, 7.453230975627935e-06, 1.0, {3, 4}, -1, -1, -1},
             {R"JOB(k.keyword LIKE '%sequel%')JOB", {0}, 0.00022359692926883805, 29.341, {5}, -1, -1, -1},
             {R"JOB(mi.info IN ('Sweden', 'Norway', 'Germany', 'Denmark', 'Swedish', 'Denish', 'Norwegian', 'German'))JOB",
              {1},
              0.010373409581739207,
              0.87,
              {6},
              -1,
              -1,
              -1},
             {R"JOB(t.production_year > 2005)JOB", {3}, 0.4006309347896937, 2.054, {7}, -1, -1, -1},
             {R"JOB(mi.info IN ('Bulgaria'))JOB", {1}, 0.00015415497191912492, 0.76, {6}, -1, -1, -1},
             {R"JOB(t.production_year > 2010)JOB", {3}, 0.15491205199358307, 2.036, {7}, -1, -1, -1},
             {R"JOB(mi.info IN ('Sweden', 'Norway', 'Germany', 'Denmark', 'Swedish', 'Denish', 'Norwegian', 'German', 'USA', 'American'))JOB",
              {1},
              0.0476332796790449,
              0.887,
              {6},
              -1,
              -1,
              -1},
             {R"JOB(t.production_year > 1990)JOB", {3}, 0.6917785463186505, 1.961, {7}, -1, -1, -1},
         },
         {0, 1, 2, 3, 4},
         {{5, 6}, {7, 8}, {9, 10}},
         {3},
         {
             {{0, 1, 2}, {1.0, 1.0, 1.0, 3.507677202504587e-06, 1.0, 3.955208059764776e-07, 3.955208059764776e-07, 1.3873593142399305e-12}},
         },
         {
             {{1, 2}, 0},
             {{0, 2}, 1},
             {{0, 1}, 2},
         },
         {}},
        {4,
         {{"it", "info_type", 113, 2},
          {"k", "keyword", 134170, 3},
          {"mi_idx", "movie_info_idx", 1380035, 5},
          {"mk", "movie_keyword", 4523930, 3},
          {"t", "title", 2528312, 12}},
         {"t.id",
          "mi_idx.movie_id",
          "mk.movie_id",
          "k.id",
          "mk.keyword_id",
          "it.id",
          "mi_idx.info_type_id",
          "it.info",
          "k.keyword",
          "mi_idx.info",
          "t.production_year"},
         {4, 2, 3, 1, 3, 0, 2, 0, 1, 2, 4},
         {
             {R"JOB(t.id = mi_idx.movie_id)JOB", {4, 2}, 3.955208059764776e-07, 1.0, {0, 1}, 0, 2, 0},
             {R"JOB(t.id = mk.movie_id)JOB", {4, 3}, 3.955208059764776e-07, 1.0, {0, 2}, 0, 2, 1},
             {R"JOB(mk.movie_id = mi_idx.movie_id)JOB", {3, 2}, 1.6697617398033516e-06, 1.0, {2, 1}, 0, 1, 0},
             {R"JOB(k.id = mk.keyword_id)JOB", {1, 3}, 7.453230975627935e-06, 1.0, {3, 4}, -1, -1, -1},
             {R"JOB(it.id = mi_idx.info_type_id)JOB", {0, 2}, 0.008849557522123894, 1.0, {5, 6}, -1, -1, -1},
             {R"JOB(it.info ='rating')JOB", {0}, 0.008849557522123894, 0.925, {7}, -1, -1, -1},
             {R"JOB(k.keyword LIKE '%sequel%')JOB", {1}, 0.00022359692926883805, 29.341, {8}, -1, -1, -1},
             {R"JOB(mi_idx.info > '5.0')JOB", {2}, 0.3751223700848167, 1.129, {9}, -1, -1, -1},
             {R"JOB(t.production_year > 2005)JOB", {4}, 0.4006309347896937, 2.054, {10}, -1, -1, -1},
             {R"JOB(mi_idx.info > '9.0')JOB", {2}, 0.006030281840677954, 1.17, {9}, -1, -1, -1},
             {R"JOB(t.production_year > 2010)JOB", {4}, 0.15491205199358307, 2.036, {10}, -1, -1, -1},
             {R"JOB(mi_idx.info > '2.0')JOB", {2}, 0.5843076443713384, 1.108, {9}, -1, -1, -1},
             {R"JOB(t.production_year > 1990)JOB", {4}, 0.6917785463186505, 1.961, {10}, -1, -1, -1},
         },
         {0, 1, 2, 3, 4, 5, 6},
         {{7, 8}, {9, 10}, {11, 12}},
         {2, 4},
         {
             {{0, 1, 2}, {1.0, 1.0, 1.0, 1.6697617398033516e-06, 1.0, 3.955208059764776e-07, 3.955208059764776e-07, 6.604255091157071e-13}},
         },
         {
             {{1, 2}, 0},
             {{0, 2}, 1},
             {{0, 1}, 2},
         },
         {3, 4}},
        {6,
         {{"ci", "cast_info", 36244344, 7},
          {"k", "keyword", 134170, 3},
          {"mk", "movie_keyword", 4523930, 3},
          {"n", "name", 4167491, 9},
          {"t", "title", 2528312, 12}},
         {"k.id",
          "mk.keyword_id",
          "t.id",
          "mk.movie_id",
          "ci.movie_id",
          "n.id",
          "ci.person_id",
          "k.keyword",
          "n.name",
          "t.production_year"},
         {1, 2, 4, 2, 0, 3, 0, 1, 3, 4},
         {
             {R"JOB(k.id = mk.keyword_id)JOB", {1, 2}, 7.453230975627935e-06, 1.0, {0, 1}, -1, -1, -1},
             {R"JOB(t.id = mk.movie_id)JOB", {4, 2}, 3.955208059764776e-07, 1.0, {2, 3}, 0, 2, 1},
             {R"JOB(t.id = ci.movie_id)JOB", {4, 0}, 3.955208059764776e-07, 1.0, {2, 4}, 0, 2, 0},
             {R"JOB(ci.movie_id = mk.movie_id)JOB", {0, 2}, 1.3159089407545708e-06, 1.0, {4, 3}, 0, 0, 1},
             {R"JOB(n.id = ci.person_id)JOB", {3, 0}, 2.3995252779190167e-07, 1.0, {5, 6}, -1, -1, -1},
             {R"JOB(k.keyword = 'marvel-cinematic-universe')JOB", {1}, 7.453230975627935e-06, 0.751, {7}, -1, -1, -1},
             {R"JOB(n.name LIKE '%Downey%Robert%')JOB", {3}, 4.799050555838033e-07, 22.02, {8}, -1, -1, -1},
             {R"JOB(t.production_year > 2010)JOB", {4}, 0.15491205199358307, 2.036, {9}, -1, -1, -1},
             {R"JOB(k.keyword IN ('superhero', 'sequel', 'second-part', 'marvel-comics', 'based-on-comic', 'tv-special', 'fight', 'violence'))JOB",
              {1},
              5.962584780502348e-05,
              0.612,
              {7},
              -1,
              -1,
              -1},
             {R"JOB(t.production_year > 2014)JOB", {4}, 0.00017323811301769718, 2.039, {9}, -1, -1, -1},
             {R"JOB(t.production_year > 2000)JOB", {4}, 0.5463934039786229, 1.947, {9}, -1, -1, -1},
         },
         {0, 1, 2, 3, 4},
         {{5, 6, 7}, {8, 6, 9}, {5, 6, 9}, {8, 6, 10}, {5, 6, 10}, {8, 10}},
         {1, 3, 4},
         {
             {{1, 2, 3}, {1.0, 1.0, 1.0, 1.3159089407545708e-06, 1.0, 3.955208059764776e-07, 3.955208059764776e-07, 5.204693648389007e-13}},
         },
         {
             {{2, 3}, 1},
             {{1, 3}, 2},
             {{1, 2}, 3},
         },
         {0, 4}},
        {10,
         {{"chn", "char_name", 3140339, 7},
          {"ci", "cast_info", 36244344, 7},
          {"cn", "company_name", 234997, 7},
          {"ct", "company_type", 4, 2},
          {"mc", "movie_companies", 2609129, 5},
          {"rt", "role_type", 12, 2},
          {"t", "title", 2528312, 12}},
         {"t.id",
          "mc.movie_id",
          "ci.movie_id",
          "chn.id",
          "ci.person_role_id",
          "rt.id",
          "ci.role_id",
          "cn.id",
          "mc.company_id",
          "ct.id",
          "mc.company_type_id",
          "ci.note",
          "cn.country_code",
          "rt.role",
          "t.production_year"},
         {6, 4, 1, 0, 1, 5, 1, 2, 4, 3, 4, 1, 2, 5, 6},
         {
             {R"JOB(t.id = mc.movie_id)JOB", {6, 4}, 3.955208059764776e-07, 1.0, {0, 1}, 0, 2, 1},
             {R"JOB(t.id = ci.movie_id)JOB", {6, 1}, 3.955208059764776e-07, 1.0, {0, 2}, 0, 2, 0},
             {R"JOB(ci.movie_id = mc.movie_id)JOB", {1, 4}, 8.488684889635207e-07, 1.0, {2, 1}, 0, 0, 1},
             {R"JOB(chn.id = ci.person_role_id)JOB", {0, 1}, 1.5438053086567426e-07, 1.0, {3, 4}, -1, -1, -1},
             {R"JOB(rt.id = ci.role_id)JOB", {5, 1}, 0.08333333333333333, 1.0, {5, 6}, -1, -1, -1},
             {R"JOB(cn.id = mc.company_id)JOB", {2, 4}, 4.255373472852845e-06, 1.0, {7, 8}, -1, -1, -1},
             {R"JOB(ct.id = mc.company_type_id)JOB", {3, 4}, 0.25, 1.0, {9, 10}, -1, -1, -1},
             {R"JOB(ci.note LIKE '%(voice)%')JOB", {1}, 0.02180588507823455, 18.153, {11}, -1, -1, -1},
             {R"JOB(ci.note LIKE '%(uncredited)%')JOB", {1}, 0.027716600416329788, 17.195, {11}, -1, -1, -1},
             {R"JOB(cn.country_code = '[ru]')JOB", {2}, 0.005791563296552722, 1.223, {12}, -1, -1, -1},
             {R"JOB(rt.role = 'actor')JOB", {5}, 0.08333333333333333, 1.24, {13}, -1, -1, -1},
             {R"JOB(t.production_year > 2005)JOB", {6}, 0.4006309347896937, 2.054, {14}, -1, -1, -1},
             {R"JOB(ci.note LIKE '%(producer)%')JOB", {1}, 0.03960449663539227, 18.468, {11}, -1, -1, -1},
             {R"JOB(t.production_year > 2010)JOB", {6}, 0.15491205199358307, 2.036, {14}, -1, -1, -1},
             {R"JOB(cn.country_code = '[us]')JOB", {2}, 0.3610386515572539, 2.748, {12}, -1, -1, -1},
             {R"JOB(t.production_year > 1990)JOB", {6}, 0.6917785463186505, 1.961, {14}, -1, -1, -1},
         },
         {0, 1, 2, 3, 4, 5, 6},
         {{7, 8, 9, 10, 11}, {12, 9, 10, 13}, {12, 14, 15}},
         {0, 6},
         {
             {{0, 1, 2}, {1.0, 1.0, 1.0, 8.488684889635207e-07, 1.0, 3.955208059764776e-07, 3.955208059764776e-07, 3.357451489228864e-13}},
         },
         {
             {{1, 2}, 0},
             {{0, 2}, 1},
             {{0, 1}, 2},
         },
         {4, 6}},
        {16,
         {{"an", "aka_name", 901343, 8},
          {"ci", "cast_info", 36244344, 7},
          {"cn", "company_name", 234997, 7},
          {"k", "keyword", 134170, 3},
          {"mc", "movie_companies", 2609129, 5},
          {"mk", "movie_keyword", 4523930, 3},
          {"n", "name", 4167491, 9},
          {"t", "title", 2528312, 12}},
         {"an.person_id",
          "n.id",
          "ci.person_id",
          "ci.movie_id",
          "t.id",
          "mk.movie_id",
          "mk.keyword_id",
          "k.id",
          "mc.movie_id",
          "mc.company_id",
          "cn.id",
          "cn.country_code",
          "k.keyword",
          "t.episode_nr"},
         {0, 6, 1, 1, 7, 5, 5, 3, 4, 4, 2, 2, 3, 7},
         {
             {R"JOB(an.person_id = n.id)JOB", {0, 6}, 2.3995252779190167e-07, 1.0, {0, 1}, 0, 0, 2},
             {R"JOB(n.id = ci.person_id)JOB", {6, 1}, 2.3995252779190167e-07, 1.0, {1, 2}, 0, 2, 1},
             {R"JOB(ci.movie_id = t.id)JOB", {1, 7}, 3.955208059764776e-07, 1.0, {3, 4}, 1, 0, 3},
             {R"JOB(t.id = mk.movie_id)JOB", {7, 5}, 3.955208059764776e-07, 1.0, {4, 5}, 1, 3, 2},
             {R"JOB(mk.keyword_id = k.id)JOB", {5, 3}, 7.453230975627935e-06, 1.0, {6, 7}, -1, -1, -1},
             {R"JOB(t.id = mc.movie_id)JOB", {7, 4}, 3.955208059764776e-07, 1.0, {4, 8}, 1, 3, 1},
             {R"JOB(mc.company_id = cn.id)JOB", {4, 2}, 4.255373472852845e-06, 1.0, {9, 10}, -1, -1, -1},
             {R"JOB(an.person_id = ci.person_id)JOB", {0, 1}, 1.114755725094402e-06, 1.0, {0, 2}, 0, 0, 1},
             {R"JOB(ci.movie_id = mc.movie_id)JOB", {1, 4}, 8.488684889635207e-07, 1.0, {3, 8}, 1, 0, 1},
             {R"JOB(ci.movie_id = mk.movie_id)JOB", {1, 5}, 1.3159089407545708e-06, 1.0, {3, 5}, 1, 0, 2},
             {R"JOB(mc.movie_id = mk.movie_id)JOB", {4, 5}, 2.9536652615568914e-06, 1.0, {8, 5}, 1, 1, 2},
             {R"JOB(cn.country_code ='[us]')JOB", {2}, 0.3610386515572539, 2.756, {11}, -1, -1, -1},
             {R"JOB(k.keyword ='character-name-in-title')JOB", {3}, 7.453230975627935e-06, 0.748, {12}, -1, -1, -1},
             {R"JOB(t.episode_nr >= 50)JOB", {7}, 0.0884989668996548, 2.601, {13}, -1, -1, -1},
             {R"JOB(t.episode_nr < 100)JOB", {7}, 0.3745210243039625, 2.587, {13}, -1, -1, -1},
             {R"JOB(t.episode_nr >= 5)JOB", {7}, 0.33542695679963547, 2.578, {13}, -1, -1, -1},
         },
         {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12},
         {},
         {0, 7},
         {
             {{0, 1, 7},
              {1.0, 1.0, 1.0, 1.114755725094402e-06, 1.0, 2.3995252779190167e-07, 2.3995252779190167e-07, 2.6748845410689597e-13}},
             {{2, 3, 5, 8, 9, 10},
              {1.0,
               1.0,
               1.0,
               8.488684889635207e-07,
               1.0,
               1.3159089407545708e-06,
               2.9536652615568914e-06,
               7.2493519511817995e-12,
               1.0,
               3.955208059764776e-07,
               3.955208059764776e-07,
               3.357451489228864e-13,
               3.955208059764776e-07,
               5.204693648389007e-13,
               1.1682360648357052e-12,
               2.867269526538576e-18}},
         },
         {
             {{1, 7}, 0},     {{0, 7}, 1},     {{0, 1}, 7},     {{3, 8, 10}, 2}, {{3, 9}, 2},  {{5, 8}, 2},     {{5, 9, 10}, 2},
             {{2, 8, 10}, 3}, {{2, 9}, 3},     {{5, 8, 9}, 3},  {{5, 10}, 3},    {{2, 8}, 5},  {{2, 9, 10}, 5}, {{3, 8, 9}, 5},
             {{3, 10}, 5},    {{2, 3, 10}, 8}, {{2, 5}, 8},     {{3, 5, 9}, 8},  {{9, 10}, 8}, {{2, 3}, 9},     {{2, 5, 10}, 9},
             {{3, 5, 8}, 9},  {{8, 10}, 9},    {{2, 3, 8}, 10}, {{2, 5, 9}, 10}, {{3, 5}, 10}, {{8, 9}, 10},
         },
         {4, 6}},
        {17,
         {{"ci", "cast_info", 36244344, 7},
          {"cn", "company_name", 234997, 7},
          {"k", "keyword", 134170, 3},
          {"mc", "movie_companies", 2609129, 5},
          {"mk", "movie_keyword", 4523930, 3},
          {"n", "name", 4167491, 9},
          {"t", "title", 2528312, 12}},
         {"n.id",
          "ci.person_id",
          "ci.movie_id",
          "t.id",
          "mk.movie_id",
          "mk.keyword_id",
          "k.id",
          "mc.movie_id",
          "mc.company_id",
          "cn.id",
          "k.keyword",
          "cn.country_code",
          "n.name"},
         {5, 0, 0, 6, 4, 4, 2, 3, 3, 1, 2, 1, 5},
         {
             {R"JOB(n.id = ci.person_id)JOB", {5, 0}, 2.3995252779190167e-07, 1.0, {0, 1}, -1, -1, -1},
             {R"JOB(ci.movie_id = t.id)JOB", {0, 6}, 3.955208059764776e-07, 1.0, {2, 3}, 0, 0, 3},
             {R"JOB(t.id = mk.movie_id)JOB", {6, 4}, 3.955208059764776e-07, 1.0, {3, 4}, 0, 3, 2},
             {R"JOB(mk.keyword_id = k.id)JOB", {4, 2}, 7.453230975627935e-06, 1.0, {5, 6}, -1, -1, -1},
             {R"JOB(t.id = mc.movie_id)JOB", {6, 3}, 3.955208059764776e-07, 1.0, {3, 7}, 0, 3, 1},
             {R"JOB(mc.company_id = cn.id)JOB", {3, 1}, 4.255373472852845e-06, 1.0, {8, 9}, -1, -1, -1},
             {R"JOB(ci.movie_id = mc.movie_id)JOB", {0, 3}, 8.488684889635207e-07, 1.0, {2, 7}, 0, 0, 1},
             {R"JOB(ci.movie_id = mk.movie_id)JOB", {0, 4}, 1.3159089407545708e-06, 1.0, {2, 4}, 0, 0, 2},
             {R"JOB(mc.movie_id = mk.movie_id)JOB", {3, 4}, 2.9536652615568914e-06, 1.0, {7, 4}, 0, 1, 2},
             {R"JOB(k.keyword ='character-name-in-title')JOB", {2}, 7.453230975627935e-06, 0.748, {10}, -1, -1, -1},
             {R"JOB(cn.country_code ='[us]')JOB", {1}, 0.3610386515572539, 2.756, {11}, -1, -1, -1},
             {R"JOB(n.name LIKE 'B%')JOB", {5}, 0.08239945809121123, 6.551, {12}, -1, -1, -1},
             {R"JOB(n.name LIKE 'Z%')JOB", {5}, 0.00868004274034425, 6.292, {12}, -1, -1, -1},
             {R"JOB(n.name LIKE 'X%')JOB", {5}, 0.000639233534037626, 6.03, {12}, -1, -1, -1},
             {R"JOB(n.name LIKE '%Bert%')JOB", {5}, 0.001251592384962559, 20.59, {12}, -1, -1, -1},
             {R"JOB(n.name LIKE '%B%')JOB", {5}, 0.12878636090635828, 19.775, {12}, -1, -1, -1},
         },
         {0, 1, 2, 3, 4, 5, 6, 7, 8, 9},
         {{10, 11}, {12}, {13}, {14}, {10}, {15}},
         {5},
         {
             {{1, 2, 4, 6, 7, 8},
              {1.0,
               1.0,
               1.0,
               8.488684889635207e-07,
               1.0,
               1.3159089407545708e-06,
               2.9536652615568914e-06,
               7.2493519511817995e-12,
               1.0,
               3.955208059764776e-07,
               3.955208059764776e-07,
               3.357451489228864e-13,
               3.955208059764776e-07,
               5.204693648389007e-13,
               1.1682360648357052e-12,
               2.867269526538576e-18}},
         },
         {
             {{2, 6, 8}, 1}, {{2, 7}, 1},    {{4, 6}, 1},    {{4, 7, 8}, 1}, {{1, 6, 8}, 2}, {{1, 7}, 2},    {{4, 6, 7}, 2}, {{4, 8}, 2},
             {{1, 6}, 4},    {{1, 7, 8}, 4}, {{2, 6, 7}, 4}, {{2, 8}, 4},    {{1, 2, 8}, 6}, {{1, 4}, 6},    {{2, 4, 7}, 6}, {{7, 8}, 6},
             {{1, 2}, 7},    {{1, 4, 8}, 7}, {{2, 4, 6}, 7}, {{6, 8}, 7},    {{1, 2, 6}, 8}, {{1, 4, 7}, 8}, {{2, 4}, 8},    {{6, 7}, 8},
         },
         {3, 5}},
        {32,
         {{"k", "keyword", 134170, 3},
          {"lt", "link_type", 18, 2},
          {"mk", "movie_keyword", 4523930, 3},
          {"ml", "movie_link", 29997, 4},
          {"t1", "title", 2528312, 12},
          {"t2", "title", 2528312, 12}},
         {"mk.keyword_id",
          "k.id",
          "t1.id",
          "mk.movie_id",
          "ml.movie_id",
          "ml.linked_movie_id",
          "t2.id",
          "lt.id",
          "ml.link_type_id",
          "k.keyword"},
         {2, 0, 4, 2, 3, 3, 5, 1, 3, 0},
         {
             {R"JOB(mk.keyword_id = k.id)JOB", {2, 0}, 7.453230975627935e-06, 1.0, {0, 1}, -1, -1, -1},
             {R"JOB(t1.id = mk.movie_id)JOB", {4, 2}, 3.955208059764776e-07, 1.0, {2, 3}, 0, 2, 0},
             {R"JOB(ml.movie_id = t1.id)JOB", {3, 4}, 3.955208059764776e-07, 1.0, {4, 2}, 0, 1, 2},
             {R"JOB(ml.linked_movie_id = t2.id)JOB", {3, 5}, 3.955208059764776e-07, 1.0, {5, 6}, -1, -1, -1},
             {R"JOB(lt.id = ml.link_type_id)JOB", {1, 3}, 0.05555555555555555, 1.0, {7, 8}, -1, -1, -1},
             {R"JOB(mk.movie_id = t1.id)JOB", {2, 4}, 3.955208059764776e-07, 1.0, {3, 2}, 0, 0, 2},
             {R"JOB(k.keyword ='10,000-mile-club')JOB", {0}, 7.453230975627935e-06, 0.746, {9}, -1, -1, -1},
             {R"JOB(k.keyword ='character-name-in-title')JOB", {0}, 7.453230975627935e-06, 0.748, {9}, -1, -1, -1},
         },
         {0, 1, 2, 3, 4, 5},
         {{6}, {7}},
         {1, 4, 5},
         {
             {{1, 2, 5}, {1.0, 1.0, 1.0, 2.1236758163971607e-06, 1.0, 3.955208059764776e-07, 3.955208059764776e-07, 8.39957970534159e-13}},
         },
         {
             {{5}, 1},
             {{1}, 5},
         },
         {0, 4}},
    };
    return groups;
}

inline Formulas getJOBOperands(const Query & query, const std::vector<int> & predicates, bool or_pairs)
{
    Formulas operands;
    for (const int predicate : predicates)
        operands.push_back(Formula::predicate(predicate));
    const auto filter_on = [&query, &predicates](size_t i)
    {
        const RelationSet relations = query.predicates[predicates[i]].relations;
        return (relations & (relations - 1)) == 0 ? relations : RelationSet{0};
    };
    for (size_t i = 0; or_pairs && i < predicates.size(); ++i)
    {
        for (size_t j = i + 1; filter_on(i) != 0 && j < predicates.size(); ++j)
        {
            if (filter_on(j) == 0 || filter_on(j) == filter_on(i))
                continue;
            operands[i] = Formula::anyOf({operands[i], operands[j]});
            operands.erase(operands.begin() + static_cast<std::ptrdiff_t>(j));
            return operands;
        }
    }
    return operands;
}

/// The join predicates and the common filters are conjuncts; the other filters of each query form one disjunct.
inline Query getJOBQuery(int group, JOBVariant variant = JOBVariant::AsWritten)
{
    const bool or_pairs = variant == JOBVariant::FilterOrs;
    const auto & groups = getJOBGroups();
    const auto found = std::find_if(groups.begin(), groups.end(), [group](const JOBGroup & g) { return g.group == group; });
    if (found == groups.end())
        throw std::out_of_range("no JOB group");
    const JOBGroup & spec = *found;
    Query query;
    for (const JOBRelation & relation : spec.relations)
    {
        query.relations.push_back({relation.alias, relation.cardinality, relation.attributes});
    }
    for (size_t column = 0; column < spec.columns.size(); ++column)
    {
        query.maps.push_back({spec.columns[column], spec.column_relations[column], 0.0, 0, true});
    }
    for (const JOBPredicate & predicate : spec.predicates)
    {
        RelationSet relations = 0;
        for (const int relation : predicate.relations)
            relations |= relationBit(relation);
        MapSet maps = 0;
        for (const int column : predicate.columns)
            maps |= mapBit(column);
        query.predicates.push_back(
            {predicate.name,
             relations,
             predicate.selectivity,
             predicate.cost,
             maps,
             predicate.equivalence,
             predicate.left,
             predicate.right});
    }
    for (const JOBClass & spec_class : spec.classes)
    {
        EquivalenceClass equivalence{0, spec_class.selectivity};
        for (const int equality : spec_class.equalities)
            equivalence.equalities |= predicateBit(equality);
        query.equalities |= equivalence.equalities;
        query.classes.push_back(std::move(equivalence));
    }
    for (const JOBImplication & rule : spec.implications)
    {
        Implication implication{0, 0, rule.equality, true};
        for (const int premise : rule.premises)
            implication.premises |= predicateBit(premise);
        implication.satisfied = implication.premises;
        query.implications.push_back(implication);
    }
    Formulas conjuncts;
    if (variant == JOBVariant::JoinOr && !spec.or_joins.empty())
    {
        for (const int predicate : spec.conjuncts)
        {
            if (predicate == spec.or_joins[0])
            {
                conjuncts.push_back(Formula::anyOf({Formula::predicate(spec.or_joins[0]), Formula::predicate(spec.or_joins[1])}));
            }
            else if (predicate != spec.or_joins[1])
            {
                conjuncts.push_back(Formula::predicate(predicate));
            }
        }
    }
    else
    {
        conjuncts = getJOBOperands(query, spec.conjuncts, or_pairs);
    }
    Formulas disjuncts;
    const auto add_filter = [&disjuncts, or_pairs](const Formula & filter)
    {
        const auto same = [&filter](const Formula & disjunct)
        { return disjunct.getKind() == Formula::Kind::Predicate && disjunct.getPredicateIndex() == filter.getPredicateIndex(); };
        if (!or_pairs || std::none_of(disjuncts.begin(), disjuncts.end(), same))
            disjuncts.push_back(filter);
    };
    for (const std::vector<int> & clause : spec.clauses)
    {
        Formulas operands = getJOBOperands(query, clause, or_pairs);
        if (operands.size() > 1)
        {
            disjuncts.push_back(Formula::allOf(std::move(operands)));
        }
        else if (operands.front().getKind() == Formula::Kind::Or)
        {
            for (const Formula & operand : operands.front().getOperands())
                add_filter(operand);
        }
        else
        {
            add_filter(operands.front());
        }
    }
    if (!disjuncts.empty())
        conjuncts.push_back(Formula::anyOf(std::move(disjuncts)));
    query.condition = Formula::allOf(std::move(conjuncts));
    query.projected = 0;
    for (const int relation : spec.projected)
        query.projected |= relationBit(relation);
    return query;
}

}
