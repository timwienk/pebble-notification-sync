package com.matejdro.pebblenotificationcenter.rules

import androidx.datastore.preferences.core.Preferences
import com.matejdro.pebblenotificationcenter.rules.keys.PreferenceKeyWithDefault
import com.matejdro.pebblenotificationcenter.rules.keys.PreferencePair
import kotlinx.coroutines.flow.Flow
import si.inova.kotlinova.core.outcome.Outcome

interface RulesRepository {
   fun getAll(): Flow<Outcome<List<RuleMetadata>>>
   fun getSingle(id: Int): Flow<Outcome<RuleMetadata?>>
   suspend fun insert(name: String): Int
   suspend fun copyRule(fromId: Int, nameOfCopy: String): Int
   suspend fun edit(ruleMetadata: RuleMetadata)

   suspend fun delete(id: Int)
   suspend fun reorder(id: Int, toIndex: Int)

   fun getRulePreferences(id: Int): Flow<Preferences>

   suspend fun updateRulePreferences(id: Int, vararg preferencesToSet: PreferencePair<*>)

   /** Removes the given options from a rule, so the rules before it decide them again. */
   suspend fun removeRulePreferences(id: Int, vararg keys: PreferenceKeyWithDefault<*>)
}

const val RULE_ID_DEFAULT_SETTINGS = 1
