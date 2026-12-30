#include "unit_tests.h"

#include "helpers.h"
#include "alchemist.h"
#include "pcg_converter.h"

#include <sstream>
#include <map>
#include <set>
#include <iostream>
#include <filesystem>
#include <assert.h>
#include <chrono>
#include <stdint.h>
#include <string>
#include <vector>
#include <cmath>

#include "rapidjson/document.h"
#include "rapidjson/istreamwrapper.h"

enum class EKnownVSTBug
{
	LowStartOffset,			// Combis: the low start offset of the timbres doesn't correspond to what is written in their program.
	GMBankIndex,			// Combis: the GM banks of the timbres (5 to 15) are exported with an index minus 1
	RawDrumKitNumber,		// Combis: drum kit number in drum timbre is wrong, it's using the PCG ID instead of the VST's
	EmptyGMDrumKit,			// Combis: GM drum kits are exported empty, but they are correct in a program
	MossTimbre,				// MOSS programs don't exist in the VST, they default back to program A000, but the VST still writes the prog number
	BankEPlaceholderName,	// Bank E is hidden in the VST, all names have placeholders ("InitialCombiE000")
};

static const std::map<EKnownVSTBug, std::string> kKnownVSTBugNames = {
	{ EKnownVSTBug::GMBankIndex, "GM bank index of a timbre" },
	{ EKnownVSTBug::RawDrumKitNumber, "raw drum kit number in a combi" },
	{ EKnownVSTBug::EmptyGMDrumKit, "empty GM drum kit in a combi" },
	{ EKnownVSTBug::MossTimbre, "MOSS timbre" },
	{ EKnownVSTBug::BankEPlaceholderName, "placeholder name in the bank E" },
};

static std::map<EKnownVSTBug, std::set<std::string>> s_knownVSTBugs;

static const std::string kGMDrumBank = "GM_Drum_";

bool doUnitTest(const PCG_Converter* converterTemplate, KorgPCG* pcg, EPatchMode type, const std::string& unitTestFolder,
	const std::string& pcgBankLetter, int pcgProgId, const std::string& patchRefName, std::string& outLog)
{
	auto isIgnoredIFXParamForUnitTest = [](const std::string& paramName, int ifxId, bool ifxState)
	{
		auto ifxPos = paramName.find("ifx");
		assert(ifxPos != std::string::npos);
		int paramIfxId = atoi(paramName.substr(ifxPos + 3, 1).c_str());

		if (ifxId == paramIfxId && !ifxState) // Disabled IFX : ignore param
		{
			return (paramName.find("control_channel") != std::string::npos
				|| paramName.find("chain") != std::string::npos
				|| paramName.find("send_1_level") != std::string::npos
				|| paramName.find("send_2_level") != std::string::npos
				);
		}

		return false;
	};

	auto isIgnoredParamForUnitTest = [](const std::string& paramName)
	{
		// Bug in the VST (EKnownVSTBug::LowStartOffset): factory Combis are not setting this param correctly (it's different from the value in the Program)
		return (paramName.find("combi_timbre") != std::string::npos && paramName.find("low_start_offset") != std::string::npos);
	};

	bool bErrors = false;

	KorgBanks* container = (type == EPatchMode::Program) ? pcg->Program : pcg->Combination;
	std::string subfolder = (type == EPatchMode::Program) ? "Program" : "Combi";
	std::string jsonPrefix = (type == EPatchMode::Program) ? "prog_" : "combi_";

	auto converter = PCG_Converter(*converterTemplate, unitTestFolder);

	unsigned char* itemData = nullptr;

	if (pcgBankLetter == kGMDrumBank) // Not in the PCG
		itemData = PCG_Converter::findGMProgram(16, pcgProgId);

	for (uint32_t i = 0; i < container->count; i++)
	{
		auto* bank = container->bank[i];
		auto bankLetter = Helpers::bankIdToLetter(bank->bank);

		if (bankLetter == pcgBankLetter)
		{
			assert(pcgProgId >= 0 && pcgProgId < 128);
			itemData = (unsigned char*)bank->item[pcgProgId]->data;
			break;
		}
	}

	if (!itemData)
	{
		outLog.append("\terror: preset not found\n");
		return false;
	}

	std::string pcgPresetName = std::string((char*)itemData, 16);
	if (pcgBankLetter == kGMDrumBank)
		pcgPresetName = pcgPresetName.substr(0, pcgPresetName.rfind(" Kit")); // "ROOM Kit" is named "ROOM" in the VST

	std::stringstream generatedStream;
	converter.patchToStream(type, 0, pcgProgId, pcgPresetName, itemData, "A", generatedStream);

	auto refPath = unitTestFolder + subfolder + "/" + patchRefName;

	std::ifstream refIfs(refPath);
	if (!refIfs.is_open())
	{
		std::cerr << "Reference json file " << refPath << " not found!!\n";
		assert(refIfs.is_open());
	}

	rapidjson::IStreamWrapper refisw{ refIfs };
	rapidjson::Document refJson;
	refJson.ParseStream(refisw);

	rapidjson::Document generatedJson;
	generatedJson.Parse(generatedStream.str().c_str());

	auto refGeneralInfo = refJson["general_program_information"].GetObject();
	auto generatedGeneralInfo = generatedJson["general_program_information"].GetObject();

	auto removeStrSpaces = [](auto& str)
	{
		str.erase(std::remove_if(str.begin(), str.end(), ::isspace), str.end());
	};

	const bool isExtreme = (pcg->model == EnumKorgModel::KORG_TRITON_EXTREME);

	auto acceptKnownBug = [&](EKnownVSTBug bug)
	{
		s_knownVSTBugs[bug].insert(unitTestFolder + subfolder + "/" + patchRefName);
		return true;
	};

	auto isMossTimbre = [&](int timbreId)
	{
		return (isExtreme && type == EPatchMode::Combi && itemData[224 + timbreId * 28 + 1] == 5);
	};

	const bool hasPlaceholderName = (isExtreme && pcgBankLetter == "E"
		&& (std::string(refGeneralInfo["name"].GetString()).rfind(type == EPatchMode::Combi ? "InitialCombiE" : "InitialProgE", 0) == 0));

	auto compareFields = [&](auto& fieldName, auto& refField, auto& generatedField)
	{
		std::string refVal = refField.IsString() ? refField.GetString() : std::to_string(refField.GetInt());
		std::string generatedVal = generatedField.IsString() ? generatedField.GetString() : std::to_string(generatedField.GetInt());

		removeStrSpaces(refVal);
		removeStrSpaces(generatedVal);

		if (refVal != generatedVal)
		{
			std::stringstream ss;
			ss << "\terror: General Info " << fieldName << ": " << refVal << " != " << generatedVal;
			outLog.append(ss.str());

			bErrors = true;
		}

		return (refVal == generatedVal);
	};

	for (auto it = refGeneralInfo.begin(); it != refGeneralInfo.end(); it++)
	{
		auto fieldName = it->name.GetString();

		if (std::string(fieldName).find("characters") != std::string::npos
			|| std::string(fieldName).find("user_sample_name_osc") != std::string::npos)
			continue;

		if (std::string(fieldName) == "number" || std::string(fieldName) == "triton_program_number")
		{
			if (generatedGeneralInfo[fieldName].GetInt() != pcgProgId)
			{
				outLog.append("\terror: General Info " + std::string(fieldName) + ": " + std::to_string(generatedGeneralInfo[fieldName].GetInt()) + "\n");
				bErrors = true;
			}
			continue;
		}

		if (std::string(fieldName).find("timbres") != std::string::npos)
		{
			auto refTimbres = refGeneralInfo[fieldName].GetArray();
			auto generatedTimbres = generatedGeneralInfo[fieldName].GetArray();

			for (uint32_t timbreId = 0; timbreId < refTimbres.Size(); timbreId++)
			{
				auto refTimbre = refTimbres[timbreId].GetObject();
				auto genTimbre = generatedTimbres[timbreId].GetObject();

				for (auto itSubField = refTimbre.begin(); itSubField != refTimbre.end(); itSubField++)
				{
					auto subFieldName = itSubField->name.GetString();

					if (std::string(subFieldName).find("bank_name") == std::string::npos
						&& std::string(subFieldName).find("user_sample_name_osc") == std::string::npos)
					{
						if (std::string(subFieldName) == "program_number" && isMossTimbre(timbreId)
							&& refTimbre[subFieldName].GetInt() == itemData[224 + timbreId * 28] && genTimbre[subFieldName].GetInt() == 0)
						{
							acceptKnownBug(EKnownVSTBug::MossTimbre);
							continue;
						}

						auto success = compareFields(subFieldName, refTimbre[subFieldName], genTimbre[subFieldName]);
						if (!success)
						{
							std::stringstream ss;
							ss << "(" << refTimbre["bank_name"].GetString() << ":" << refTimbre["program_number"].GetInt() << ")\n";
							outLog.append(ss.str());
						}
					}
				}
			}
		}
		else
		{
			const std::string field = fieldName;
			if (hasPlaceholderName && (field == "name" || field == "category" || field == "categoryIndex"))
			{
				acceptKnownBug(EKnownVSTBug::BankEPlaceholderName);
				continue;
			}

			auto success = compareFields(fieldName, refGeneralInfo[fieldName], generatedGeneralInfo[fieldName]);
			if (!success)
				outLog.append("\n");
		}
	}

	auto refPresetName = std::string(refGeneralInfo["name"].GetString());
	auto generatedPresetName = std::string(generatedGeneralInfo["name"].GetString());

	removeStrSpaces(refPresetName);
	removeStrSpaces(generatedPresetName);
	assert(hasPlaceholderName || refPresetName.compare(generatedPresetName.c_str()) == 0);

	auto refParams = refJson["dsp_settings"].GetArray();
	auto generatedParams = generatedJson["dsp_settings"].GetArray();


	struct TimbreDrumKit
	{
		bool isDrum = false;
		int kit = -1;
		bool isRefEmpty = true;
	};
	std::map<int, TimbreDrumKit> timbreKits;

	auto splitTimbreParam = [](const std::string& paramName, int& outTimbre, std::string& outName)
	{
		const std::string prefix = "combi_timbre_";
		if (paramName.rfind(prefix, 0) != 0)
			return false;
		outTimbre = atoi(paramName.substr(prefix.size(), 1).c_str());
		outName = paramName.substr(prefix.size() + 2);
		return true;
	};

	const std::string kDrumKitParam = "user_drumkit_parameter_";
	const std::string kDrumKitNoParam = "osc_1_hi_sample_no.";

	auto getEmptyDrumKitValue = [&](const std::string& name)
	{
		if (name.rfind(kDrumKitParam + "name_", 0) == 0)
			return static_cast<int>(' ');
		return name.find("velocity_sample_switch") != std::string::npos ? 1 : 0;
	};

	if (isExtreme && type == EPatchMode::Combi)
	{
		int timbre = 0;
		std::string name;
		for (auto& param : generatedParams)
		{
			if (!splitTimbreParam(param["key"].GetString(), timbre, name))
				continue;
			if (name == "common_oscillator_mode")
				timbreKits[timbre].isDrum = param["value"].GetInt() == 2;
			else if (name == kDrumKitNoParam)
				timbreKits[timbre].kit = param["value"].GetInt();
		}
		for (auto& param : refParams)
		{
			if (splitTimbreParam(param["key"].GetString(), timbre, name) && name.rfind(kDrumKitParam, 0) == 0 && param["value"].GetInt() != getEmptyDrumKitValue(name))
				timbreKits[timbre].isRefEmpty = false;
		}
	}

	auto isKnownParamDifference = [&](const std::string& paramName, int refVal, int generatedVal)
	{
		int timbre = 0;
		std::string name;
		if (!isExtreme || !splitTimbreParam(paramName, timbre, name))
			return false;

		if (isMossTimbre(timbre - 1) && generatedVal == 0
			&& ((name == "program_bank" && refVal == 4) || (name == "program_no" && refVal == itemData[224 + (timbre - 1) * 28])))
			return acceptKnownBug(EKnownVSTBug::MossTimbre);

		if (name == "program_bank" && generatedVal >= 5 && generatedVal <= 15 && refVal == generatedVal - 1)
			return acceptKnownBug(EKnownVSTBug::GMBankIndex);

		const auto& drumKit = timbreKits[timbre];
		if (drumKit.isDrum)
		{
			if (name == kDrumKitNoParam && refVal >= 64 && refVal <= 152 && generatedVal == Helpers::convertDrumKitNo(refVal))
				return acceptKnownBug(EKnownVSTBug::RawDrumKitNumber);

			if (name.rfind(kDrumKitParam, 0) == 0 && drumKit.isRefEmpty && Helpers::isGMDrumKit(drumKit.kit))
				return acceptKnownBug(EKnownVSTBug::EmptyGMDrumKit);
		}

		return false;
	};

	bool bPrintErrorHeader = true;

	std::map<int, bool> ifxStates;

	const int generatedParamsCount = generatedParams.Size();
	const int refParamsCount = refParams.Size();

	int generatedParamId = 0;
	for (int refParamId = 0; refParamId < refParamsCount; )
	{
		auto& refParam = refParams[refParamId];

		auto refParamIndex = refParam["index"].GetInt();
		std::string refParamName = refParam["key"].GetString();
		auto refParamVal = refParam["value"].GetInt();

		auto ifxPos = refParamName.find("ifx");
		int ifxId = 0;
		if (ifxPos != std::string::npos)
		{
			ifxId = atoi(refParamName.substr(ifxPos + 3, 1).c_str());

			if (refParamName.find("onoff") != std::string::npos)
			{
				ifxStates[ifxId] = refParamVal;
			}
		}

		// Triton VST version 1281 doesn't export knob1 to knob4 anymore
		while (generatedParamId < generatedParamsCount
			&& generatedParams[generatedParamId]["index"].GetInt() < refParamIndex
			&& std::string(generatedParams[generatedParamId]["key"].GetString()).rfind(jsonPrefix + "knob", 0) == 0)
		{
			generatedParamId++;
		}

		if (generatedParamId >= generatedParamsCount)
			break;

		auto& generatedParam = generatedParams[generatedParamId];
		auto generatedParamIndex = generatedParam["index"].GetInt();

		assert(generatedParamIndex >= refParamIndex);
		if (generatedParamIndex > refParamIndex)
		{
			while (generatedParamIndex != refParamIndex)
			{
				if (!Helpers::isIgnoredParam(refParamName))
				{
					std::stringstream ss;
					ss << "\n\terror: Missing Param " << refParamName << "(" << refParamVal << ")";
					outLog.append(ss.str());
				}

				refParamId++;
				refParam = refParams[refParamId];
				refParamIndex = refParam["index"].GetInt();
			}
		}

		if (!Helpers::isIgnoredParam(refParamName)
			&& (!ifxId || !isIgnoredIFXParamForUnitTest(refParamName, ifxId, ifxStates[ifxId]))
			&& !isIgnoredParamForUnitTest(refParamName))
		{
			auto generatedParamVal = generatedParam["value"].GetInt();
			if (refParamVal != generatedParamVal && !isKnownParamDifference(refParamName, refParamVal, generatedParamVal))
			{
				if (bPrintErrorHeader)
				{
					outLog.append("\t ---- Left: Ref Json ---- Right: Converted from PCG\n");
					bPrintErrorHeader = false;
				}

				std::stringstream ss;
				ss << "\terror: Param " << refParamName << ": " << refParamVal << " != " << generatedParamVal << "\n";
				outLog.append(ss.str());

				bErrors = true;
			}
		}

		refParamId++;
		generatedParamId++;
	}

	return !bErrors;
}

static std::filesystem::path findUnitTestFolder()
{
	for (auto folder = getExecutableFolder(); ; folder = folder.parent_path())
	{
		if (std::filesystem::is_directory(folder / "UnitTest"))
			return folder / "UnitTest";
		if (folder == folder.parent_path())
			return {};
	}
}

void doUnitTests()
{
	const auto unitTestFolder = findUnitTestFolder();

	auto processTests = [&](const std::string& factoryName, const std::string& subfolder, auto type)
	{
		const std::string unitTestFolderRoot = (unitTestFolder / subfolder).string() + "/";
		const std::string refPCGPath = (getDataPath() / ("Factory_" + factoryName + ".PCG")).string();

		EnumKorgModel model;
		auto* pcg = LoadTritonPCG(refPCGPath.c_str(), model);
		if (!pcg)
		{
			std::cerr << "Couldn't load " << refPCGPath << "\n";
			return;
		}

		assert((factoryName == "Triton" && model == EnumKorgModel::KORG_TRITON)
			|| (factoryName == "TritonExtreme" && model == EnumKorgModel::KORG_TRITON_EXTREME));

		auto converterTemplate = PCG_Converter(pcg->model, pcg, "");

		std::string typeStr = type == EPatchMode::Combi ? "Combi" : "Program";
		std::cout << "\n### Unit Tests for: " << subfolder << " - " << typeStr << "### \n";

		const std::string unitTestsFolder = unitTestFolderRoot + typeStr + "/";

		for (const auto& entry : std::filesystem::directory_iterator(unitTestsFolder))
		{
			if (!entry.is_regular_file())
				continue;

			if (entry.path().extension() != ".patch")
				continue;

			const auto filename = entry.path().filename().string();
			const auto patchName = entry.path().stem().string();
			const auto pcg_bank = patchName.substr(0, patchName.size() - 3);
			const auto pcg_program = atoi(patchName.substr(patchName.size() - 3).c_str());

			std::string outLog;
			auto retValue = doUnitTest(&converterTemplate, pcg, type, unitTestFolderRoot, pcg_bank, pcg_program, filename, outLog);

			std::cout << patchName << (retValue ? ": OK " : ": ERRORS:\n");

			if (!outLog.empty())
				std::cout << outLog;
		}
	};

	if (unitTestFolder.empty())
	{
		std::cerr << "\nUnitTest folder not found in the parents of " << getExecutableFolder().string() << ": skipping the comparisons with the VST patches\n";
		return;
	}

	auto t1 = std::chrono::high_resolution_clock::now();

	processTests("TritonExtreme", "TritonExtreme", EPatchMode::Combi);
	processTests("TritonExtreme", "TritonExtreme", EPatchMode::Program);

	// Optional: larger set of unit tests (not on github)
	if (std::filesystem::exists(unitTestFolder / "TritonExtreme_Extra"))
	{
		processTests("TritonExtreme", "TritonExtreme_Extra", EPatchMode::Combi);
		processTests("TritonExtreme", "TritonExtreme_Extra", EPatchMode::Program);
	}

	processTests("Triton", "Triton", EPatchMode::Combi);
	processTests("Triton", "Triton", EPatchMode::Program);

	std::cout << "\n\nKnown VST bugs, accepted by the tests (see EKnownVSTBug):\n";
	for (auto& [bug, patches] : s_knownVSTBugs)
		std::cout << "\t" << kKnownVSTBugNames.at(bug) << ": " << patches.size() << " patch(es)\n";

	auto t2 = std::chrono::high_resolution_clock::now();
	std::chrono::duration<double, std::milli> ms_double = t2 - t1;
	std::cout << "\n\nFinished Units Tests in " << std::round((int)(ms_double.count() / 1000)) << "sec \n";
}
