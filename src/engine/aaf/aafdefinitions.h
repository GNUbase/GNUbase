// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

// The class, property and type definitions of the AAF object model that an exported AAF file (aafwriter.cpp) uses, with
// the ids and names the format's object specification gives them. Every AAF file carries the definitions of what it
// contains in its meta-dictionary, so that readers know how to read it; the writer also takes the names of the storages
// from here. Only what the export writes is listed.
namespace gnubase::engine::aaf
{
	// A class of objects: its id is 0D010101-0101-<code>00-060E2B3402060101, or 0D010101-<code>-0000-060E2B3402060101
	// for the meta-dictionary's own classes, with codes from 0x0200 on.
	struct ClassDefinition
	{
		uint16_t code;
		const char* name;
		uint16_t parent; // its own code for the root class
		bool concrete;
	};

	// A property of a class: its id is <id1>-<id2>-<id3>-060E2B34010101<version>.
	struct PropertyDefinition
	{
		uint16_t owner; // the class's code
		uint16_t pid;
		const char* name;
		uint32_t id1;
		uint16_t id2;
		uint16_t id3;
		uint8_t version;
		uint32_t type; // a TypeDefinition's id
		bool optional;
		bool unique; // the key of the objects in sets
	};

	// The kinds of types: the code of their definitions' class is 0x0200 and the kind.
	enum class TypeKind : uint8_t
	{
		Integer = 0x04,         // count bytes, target 1 for signed ones
		StrongReference = 0x05, // to an object of the class with the code target
		WeakReference = 0x06,   // to a definition of the class with the code target
		Enumeration = 0x07,     // of the integer type target, details "name=value ..."
		FixedArray = 0x08,      // count elements of the type target
		VariableArray = 0x09,
		Set = 0x0a,
		String = 0x0b,
		Stream = 0x0c,
		Record = 0x0d, // details "member=type ..."
		Rename = 0x0e,
		ExtendibleEnumeration = 0x20, // of usage codes: details "name=third part of the id ..."
		Indirect = 0x21,
		Character = 0x23
	};

	// A type of property values: its id is <id>-0000-0000-060E2B3401040101.
	struct TypeDefinition
	{
		uint32_t id;
		TypeKind kind;
		const char* name;
		uint32_t target;
		uint8_t count;
		const char* details;
	};

	inline constexpr ClassDefinition g_classes[] = {
		{0x01, "InterchangeObject", 0x01, false},
		{0x02, "Component", 0x01, false},
		{0x03, "Segment", 0x02, false},
		{0x09, "Filler", 0x03, true},
		{0x0a, "OperationGroup", 0x03, true},
		{0x0f, "Sequence", 0x03, true},
		{0x10, "SourceReference", 0x03, false},
		{0x11, "SourceClip", 0x10, true},
		{0x14, "Timecode", 0x03, true},
		{0x17, "Transition", 0x02, true},
		{0x18, "ContentStorage", 0x01, true},
		{0x19, "ControlPoint", 0x01, true},
		{0x1a, "DefinitionObject", 0x01, false},
		{0x1b, "DataDefinition", 0x1a, true},
		{0x1c, "OperationDefinition", 0x1a, true},
		{0x1d, "ParameterDefinition", 0x1a, true},
		{0x20, "ContainerDefinition", 0x1a, true},
		{0x21, "InterpolationDefinition", 0x1a, true},
		{0x22, "Dictionary", 0x01, true},
		{0x23, "EssenceData", 0x01, true},
		{0x24, "EssenceDescriptor", 0x01, false},
		{0x25, "FileDescriptor", 0x24, false},
		{0x26, "AIFCDescriptor", 0x25, true},
		{0x2c, "WAVEDescriptor", 0x25, true},
		{0x2f, "Header", 0x01, true},
		{0x30, "Identification", 0x01, true},
		{0x31, "Locator", 0x01, false},
		{0x32, "NetworkLocator", 0x31, true},
		{0x34, "Mob", 0x01, false},
		{0x35, "CompositionMob", 0x34, true},
		{0x36, "MasterMob", 0x34, true},
		{0x37, "SourceMob", 0x34, true},
		{0x38, "MobSlot", 0x01, false},
		{0x3b, "TimelineMobSlot", 0x38, true},
		{0x3c, "Parameter", 0x01, false},
		{0x3d, "ConstantValue", 0x3c, true},
		{0x3e, "VaryingValue", 0x3c, true},
		{0x0201, "ClassDefinition", 0x0224, true},
		{0x0202, "PropertyDefinition", 0x0224, true},
		{0x0203, "TypeDefinition", 0x0224, false},
		{0x0204, "TypeDefinitionInteger", 0x0203, true},
		{0x0205, "TypeDefinitionStrongObjectReference", 0x0203, true},
		{0x0206, "TypeDefinitionWeakObjectReference", 0x0203, true},
		{0x0207, "TypeDefinitionEnumeration", 0x0203, true},
		{0x0208, "TypeDefinitionFixedArray", 0x0203, true},
		{0x0209, "TypeDefinitionVariableArray", 0x0203, true},
		{0x020a, "TypeDefinitionSet", 0x0203, true},
		{0x020b, "TypeDefinitionString", 0x0203, true},
		{0x020c, "TypeDefinitionStream", 0x0203, true},
		{0x020d, "TypeDefinitionRecord", 0x0203, true},
		{0x020e, "TypeDefinitionRename", 0x0203, true},
		{0x0220, "TypeDefinitionExtendibleEnumeration", 0x0203, true},
		{0x0221, "TypeDefinitionIndirect", 0x0203, true},
		{0x0223, "TypeDefinitionCharacter", 0x0203, true},
		{0x0224, "MetaDefinition", 0x0224, false},
		{0x0225, "MetaDictionary", 0x0225, true},
	};

	inline constexpr PropertyDefinition g_properties[] = {
		{0x01, 0x0101, "ObjClass", 0x06010104, 0x0101, 0x0000, 0x02, 0x05010100, false, false},
		{0x02, 0x0201, "DataDefinition", 0x04070100, 0x0000, 0x0000, 0x02, 0x05010300, false, false},
		{0x02, 0x0202, "Length", 0x07020201, 0x0103, 0x0000, 0x02, 0x01012002, true, false},
		{0x0a, 0x0b01, "Operation", 0x05300506, 0x0000, 0x0000, 0x02, 0x05010700, false, false},
		{0x0a, 0x0b02, "InputSegments", 0x06010104, 0x0602, 0x0000, 0x02, 0x05060600, true, false},
		{0x0a, 0x0b03, "Parameters", 0x06010104, 0x060a, 0x0000, 0x02, 0x05060a00, true, false},
		{0x0f, 0x1001, "Components", 0x06010104, 0x0609, 0x0000, 0x02, 0x05060100, false, false},
		{0x10, 0x1101, "SourceID", 0x06010103, 0x0100, 0x0000, 0x02, 0x01030200, true, false},
		{0x10, 0x1102, "SourceMobSlotID", 0x06010103, 0x0200, 0x0000, 0x02, 0x01010300, false, false},
		{0x11, 0x1201, "StartTime", 0x07020103, 0x0104, 0x0000, 0x02, 0x01012001, true, false},
		{0x11, 0x1202, "FadeInLength", 0x07020201, 0x0105, 0x0200, 0x02, 0x01012002, true, false},
		{0x11, 0x1203, "FadeInType", 0x05300501, 0x0000, 0x0000, 0x01, 0x02010107, true, false},
		{0x11, 0x1204, "FadeOutLength", 0x07020201, 0x0105, 0x0300, 0x02, 0x01012002, true, false},
		{0x11, 0x1205, "FadeOutType", 0x05300502, 0x0000, 0x0000, 0x01, 0x02010107, true, false},
		{0x14, 0x1501, "Start", 0x07020103, 0x0105, 0x0000, 0x02, 0x01012001, false, false},
		{0x14, 0x1502, "FPS", 0x04040101, 0x0206, 0x0000, 0x02, 0x01010200, false, false},
		{0x14, 0x1503, "Drop", 0x04040101, 0x0500, 0x0000, 0x01, 0x01040100, false, false},
		{0x17, 0x1801, "OperationGroup", 0x06010104, 0x0205, 0x0000, 0x02, 0x05020500, false, false},
		{0x17, 0x1802, "CutPoint", 0x07020103, 0x0106, 0x0000, 0x02, 0x01012001, false, false},
		{0x18, 0x1901, "Mobs", 0x06010104, 0x0501, 0x0000, 0x02, 0x05050700, false, false},
		{0x18, 0x1902, "EssenceData", 0x06010104, 0x0502, 0x0000, 0x02, 0x05050500, true, false},
		{0x19, 0x1a02, "Value", 0x0530050d, 0x0000, 0x0000, 0x02, 0x04100300, false, false},
		{0x19, 0x1a03, "Time", 0x07020103, 0x1002, 0x0100, 0x02, 0x03010100, false, false},
		{0x1a, 0x1b01, "Identification", 0x01011503, 0x0000, 0x0000, 0x02, 0x01030100, false, true},
		{0x1a, 0x1b02, "Name", 0x01070102, 0x0301, 0x0000, 0x02, 0x01100200, false, false},
		{0x1a, 0x1b03, "Description", 0x03020301, 0x0201, 0x0000, 0x02, 0x01100200, true, false},
		{0x1c, 0x1e01, "DataDefinition", 0x05300509, 0x0000, 0x0000, 0x02, 0x05010300, false, false},
		{0x1c, 0x1e07, "NumberInputs", 0x05300504, 0x0000, 0x0000, 0x01, 0x01010700, false, false},
		{0x1c, 0x1e09, "ParametersDefined", 0x06010104, 0x0302, 0x0000, 0x02, 0x05030e00, true, false},
		{0x1d, 0x1f01, "Type", 0x06010104, 0x0106, 0x0000, 0x02, 0x05010900, false, false},
		{0x22, 0x2603, "OperationDefinitions", 0x06010104, 0x0503, 0x0000, 0x02, 0x05050800, true, false},
		{0x22, 0x2604, "ParameterDefinitions", 0x06010104, 0x0504, 0x0000, 0x02, 0x05050900, true, false},
		{0x22, 0x2605, "DataDefinitions", 0x06010104, 0x0505, 0x0000, 0x02, 0x05050400, true, false},
		{0x22, 0x2608, "ContainerDefinitions", 0x06010104, 0x0508, 0x0000, 0x02, 0x05050300, true, false},
		{0x22, 0x2609, "InterpolationDefinitions", 0x06010104, 0x0509, 0x0000, 0x02, 0x05050600, true, false},
		{0x23, 0x2701, "MobID", 0x06010106, 0x0100, 0x0000, 0x02, 0x01030200, false, true},
		{0x23, 0x2702, "Data", 0x04070200, 0x0000, 0x0000, 0x02, 0x04100200, false, false},
		{0x24, 0x2f01, "Locator", 0x06010104, 0x0603, 0x0000, 0x02, 0x05060400, true, false},
		{0x25, 0x3001, "SampleRate", 0x04060101, 0x0000, 0x0000, 0x01, 0x03010100, false, false},
		{0x25, 0x3002, "Length", 0x04060102, 0x0000, 0x0000, 0x01, 0x01012002, false, false},
		{0x25, 0x3004, "ContainerFormat", 0x06010104, 0x0102, 0x0000, 0x02, 0x05010200, true, false},
		{0x26, 0x3101, "Summary", 0x03030302, 0x0200, 0x0000, 0x02, 0x04100100, false, false},
		{0x2c, 0x3801, "Summary", 0x03030302, 0x0100, 0x0000, 0x02, 0x04100100, false, false},
		{0x2f, 0x3b01, "ByteOrder", 0x03010201, 0x0200, 0x0000, 0x01, 0x01010600, false, false},
		{0x2f, 0x3b02, "LastModified", 0x07020110, 0x0204, 0x0000, 0x02, 0x03010700, false, false},
		{0x2f, 0x3b03, "Content", 0x06010104, 0x0201, 0x0000, 0x02, 0x05020100, false, false},
		{0x2f, 0x3b04, "Dictionary", 0x06010104, 0x0202, 0x0000, 0x02, 0x05020200, false, false},
		{0x2f, 0x3b05, "Version", 0x03010201, 0x0500, 0x0000, 0x02, 0x03010300, false, false},
		{0x2f, 0x3b06, "IdentificationList", 0x06010104, 0x0604, 0x0000, 0x02, 0x05060300, false, false},
		{0x2f, 0x3b07, "ObjectModelVersion", 0x03010201, 0x0400, 0x0000, 0x02, 0x01010300, true, false},
		{0x30, 0x3c01, "CompanyName", 0x05200701, 0x0201, 0x0000, 0x02, 0x01100200, false, false},
		{0x30, 0x3c02, "ProductName", 0x05200701, 0x0301, 0x0000, 0x02, 0x01100200, false, false},
		{0x30, 0x3c04, "ProductVersionString", 0x05200701, 0x0501, 0x0000, 0x02, 0x01100200, false, false},
		{0x30, 0x3c05, "ProductID", 0x05200701, 0x0700, 0x0000, 0x02, 0x01030100, false, false},
		{0x30, 0x3c06, "Date", 0x07020110, 0x0203, 0x0000, 0x02, 0x03010700, false, false},
		{0x30, 0x3c09, "GenerationAUID", 0x05200701, 0x0100, 0x0000, 0x02, 0x01030100, false, false},
		{0x32, 0x4001, "URLString", 0x01020101, 0x0100, 0x0000, 0x01, 0x01100200, false, false},
		{0x34, 0x4401, "MobID", 0x01011510, 0x0000, 0x0000, 0x01, 0x01030200, false, true},
		{0x34, 0x4402, "Name", 0x01030302, 0x0100, 0x0000, 0x01, 0x01100200, true, false},
		{0x34, 0x4403, "Slots", 0x06010104, 0x0605, 0x0000, 0x02, 0x05060500, false, false},
		{0x34, 0x4404, "LastModified", 0x07020110, 0x0205, 0x0000, 0x02, 0x03010700, false, false},
		{0x34, 0x4405, "CreationTime", 0x07020110, 0x0103, 0x0000, 0x02, 0x03010700, false, false},
		{0x34, 0x4408, "UsageCode", 0x05010108, 0x0000, 0x0000, 0x07, 0x02020104, true, false},
		{0x37, 0x4701, "EssenceDescription", 0x06010104, 0x0203, 0x0000, 0x02, 0x05020300, false, false},
		{0x38, 0x4801, "SlotID", 0x01070101, 0x0000, 0x0000, 0x02, 0x01010300, false, false},
		{0x38, 0x4802, "SlotName", 0x01070102, 0x0100, 0x0000, 0x02, 0x01100200, true, false},
		{0x38, 0x4803, "Segment", 0x06010104, 0x0204, 0x0000, 0x02, 0x05020600, false, false},
		{0x38, 0x4804, "PhysicalTrackNumber", 0x01040103, 0x0000, 0x0000, 0x02, 0x01010300, true, false},
		{0x3b, 0x4b01, "EditRate", 0x05300405, 0x0000, 0x0000, 0x02, 0x03010100, false, false},
		{0x3b, 0x4b02, "Origin", 0x07020103, 0x0103, 0x0000, 0x02, 0x01012001, false, false},
		{0x3c, 0x4c01, "Definition", 0x06010104, 0x0104, 0x0000, 0x02, 0x01030100, false, false},
		{0x3d, 0x4d01, "Value", 0x05300507, 0x0000, 0x0000, 0x02, 0x04100300, false, false},
		{0x3e, 0x4e01, "Interpolation", 0x06010104, 0x0105, 0x0000, 0x02, 0x05010500, false, false},
		{0x3e, 0x4e02, "PointList", 0x06010104, 0x0606, 0x0000, 0x02, 0x05060200, false, false},
		{0x0201, 0x0008, "ParentClass", 0x06010107, 0x0100, 0x0000, 0x02, 0x05010100, false, false},
		{0x0201, 0x0009, "Properties", 0x06010107, 0x0200, 0x0000, 0x02, 0x05050b00, true, false},
		{0x0201, 0x000a, "IsConcrete", 0x06010107, 0x0300, 0x0000, 0x02, 0x01040100, false, false},
		{0x0202, 0x000b, "Type", 0x06010107, 0x0400, 0x0000, 0x02, 0x01030100, false, false},
		{0x0202, 0x000c, "IsOptional", 0x03010202, 0x0100, 0x0000, 0x02, 0x01040100, false, false},
		{0x0202, 0x000d, "LocalIdentification", 0x06010107, 0x0500, 0x0000, 0x02, 0x01010200, false, false},
		{0x0202, 0x000e, "IsUniqueIdentifier", 0x06010107, 0x0600, 0x0000, 0x02, 0x01040100, true, false},
		{0x0204, 0x000f, "Size", 0x03010203, 0x0100, 0x0000, 0x02, 0x01010100, false, false},
		{0x0204, 0x0010, "IsSigned", 0x03010203, 0x0200, 0x0000, 0x02, 0x01040100, false, false},
		{0x0205, 0x0011, "ReferencedType", 0x06010107, 0x0900, 0x0000, 0x02, 0x05010100, false, false},
		{0x0206, 0x0012, "ReferencedType", 0x06010107, 0x0a00, 0x0000, 0x02, 0x05010100, false, false},
		{0x0206, 0x0013, "TargetSet", 0x03010203, 0x0b00, 0x0000, 0x02, 0x04010600, false, false},
		{0x0207, 0x0014, "ElementType", 0x06010107, 0x0b00, 0x0000, 0x02, 0x05010900, false, false},
		{0x0207, 0x0015, "ElementNames", 0x03010203, 0x0400, 0x0000, 0x02, 0x04010500, false, false},
		{0x0207, 0x0016, "ElementValues", 0x03010203, 0x0500, 0x0000, 0x02, 0x04010400, false, false},
		{0x0208, 0x0017, "ElementType", 0x06010107, 0x0c00, 0x0000, 0x02, 0x05010900, false, false},
		{0x0208, 0x0018, "ElementCount", 0x03010203, 0x0300, 0x0000, 0x02, 0x01010300, false, false},
		{0x0209, 0x0019, "ElementType", 0x06010107, 0x0d00, 0x0000, 0x02, 0x05010900, false, false},
		{0x020a, 0x001a, "ElementType", 0x06010107, 0x0e00, 0x0000, 0x02, 0x05010900, false, false},
		{0x020b, 0x001b, "ElementType", 0x06010107, 0x0f00, 0x0000, 0x02, 0x05010900, false, false},
		{0x020d, 0x001c, "MemberTypes", 0x06010107, 0x1100, 0x0000, 0x02, 0x05040200, false, false},
		{0x020d, 0x001d, "MemberNames", 0x03010203, 0x0600, 0x0000, 0x02, 0x04010500, false, false},
		{0x020e, 0x001e, "RenamedType", 0x06010107, 0x1200, 0x0000, 0x02, 0x05010900, false, false},
		{0x0220, 0x001f, "ElementNames", 0x03010203, 0x0700, 0x0000, 0x02, 0x04010500, false, false},
		{0x0220, 0x0020, "ElementValues", 0x03010203, 0x0800, 0x0000, 0x02, 0x04010600, false, false},
		{0x0224, 0x0005, "Identification", 0x06010107, 0x1300, 0x0000, 0x02, 0x01030100, false, true},
		{0x0224, 0x0006, "Name", 0x03020401, 0x0201, 0x0000, 0x02, 0x01100200, false, false},
		{0x0225, 0x0003, "ClassDefinitions", 0x06010107, 0x0700, 0x0000, 0x02, 0x05050100, true, false},
		{0x0225, 0x0004, "TypeDefinitions", 0x06010107, 0x0800, 0x0000, 0x02, 0x05050c00, true, false},
	};

	inline constexpr TypeDefinition g_types[] = {
		{0x05010100, TypeKind::WeakReference, "ClassDefinitionWeakReference", 0x0201, 0, ""},
		{0x05010300, TypeKind::WeakReference, "DataDefinitionWeakReference", 0x1b, 0, ""},
		{0x01010800, TypeKind::Integer, "aafInt64", 1, 8, ""},
		{0x01012002, TypeKind::Rename, "aafLengthType", 0x01010800, 0, ""},
		{0x05010700, TypeKind::WeakReference, "OperationDefinitionWeakReference", 0x1c, 0, ""},
		{0x05020600, TypeKind::StrongReference, "kAAFTypeID_SegmentStrongReference", 0x03, 0, ""},
		{0x05060600, TypeKind::VariableArray, "kAAFTypeID_SegmentStrongReferenceVector", 0x05020600, 0, ""},
		{0x05021600, TypeKind::StrongReference, "kAAFTypeID_ParameterStrongReference", 0x3c, 0, ""},
		{0x05060a00, TypeKind::VariableArray, "kAAFTypeID_ParameterStrongReferenceVector", 0x05021600, 0, ""},
		{0x05020b00, TypeKind::StrongReference, "kAAFTypeID_ComponentStrongReference", 0x02, 0, ""},
		{0x05060100, TypeKind::VariableArray, "kAAFTypeID_ComponentStrongReferenceVector", 0x05020b00, 0, ""},
		{0x01010100, TypeKind::Integer, "aafUInt8", 0, 1, ""},
		{0x04010200, TypeKind::FixedArray, "aafUInt8Array12", 0x01010100, 12, ""},
		{0x01010300, TypeKind::Integer, "aafUInt32", 0, 4, ""},
		{0x01010200, TypeKind::Integer, "aafUInt16", 0, 2, ""},
		{0x04010800, TypeKind::FixedArray, "aafUInt8Array8", 0x01010100, 8, ""},
		{0x01030100, TypeKind::Record, "AUID", 0, 0, "Data1=01010300 Data2=01010200 Data3=01010200 Data4=04010800"},
		{0x01030200, TypeKind::Record, "MobIDType", 0, 0,
			"SMPTELabel=04010200 length=01010100 instanceHigh=01010100 instanceMid=01010100 instanceLow=01010100 "
			"material=01030100"},
		{0x01012001, TypeKind::Rename, "aafPositionType", 0x01010800, 0, ""},
		{0x02010107, TypeKind::Enumeration, "FadeType", 0x01010100, 0, "FadeNone=0 FadeLinearAmp=1 FadeLinearPower=2"},
		{0x01040100, TypeKind::Enumeration, "Boolean", 0x01010100, 0, "False=0 True=1"},
		{0x05020500, TypeKind::StrongReference, "kAAFTypeID_OperationGroupStrongReference", 0x0a, 0, ""},
		{0x05021300, TypeKind::StrongReference, "kAAFTypeID_MobStrongReference", 0x34, 0, ""},
		{0x05050700, TypeKind::Set, "kAAFTypeID_MobStrongReferenceSet", 0x05021300, 0, ""},
		{0x05020f00, TypeKind::StrongReference, "kAAFTypeID_EssenceDataStrongReference", 0x23, 0, ""},
		{0x05050500, TypeKind::Set, "kAAFTypeID_EssenceDataStrongReferenceSet", 0x05020f00, 0, ""},
		{0x04100300, TypeKind::Indirect, "aafIndirect", 0, 0, ""},
		{0x01010700, TypeKind::Integer, "aafInt32", 1, 4, ""},
		{0x03010100, TypeKind::Record, "Rational", 0, 0, "Numerator=01010700 Denominator=01010700"},
		{0x01100100, TypeKind::Character, "aafCharacter", 0, 0, ""},
		{0x01100200, TypeKind::String, "aafString", 0x01100100, 0, ""},
		{0x05010800, TypeKind::WeakReference, "ParameterDefinitionWeakReference", 0x1d, 0, ""},
		{0x05030e00, TypeKind::Set, "kAAFTypeID_ParameterDefinitionWeakReferenceSet", 0x05010800, 0, ""},
		{0x05010900, TypeKind::WeakReference, "TypeDefinitionWeakReference", 0x0203, 0, ""},
		{0x05021500, TypeKind::StrongReference, "kAAFTypeID_OperationDefinitionStrongReference", 0x1c, 0, ""},
		{0x05050800, TypeKind::Set, "kAAFTypeID_OperationDefinitionStrongReferenceSet", 0x05021500, 0, ""},
		{0x05021700, TypeKind::StrongReference, "kAAFTypeID_ParameterDefinitionStrongReference", 0x1d, 0, ""},
		{0x05050900, TypeKind::Set, "kAAFTypeID_ParameterDefinitionStrongReferenceSet", 0x05021700, 0, ""},
		{0x05020e00, TypeKind::StrongReference, "kAAFTypeID_DataDefinitionStrongReference", 0x1b, 0, ""},
		{0x05050400, TypeKind::Set, "kAAFTypeID_DataDefinitionStrongReferenceSet", 0x05020e00, 0, ""},
		{0x05020c00, TypeKind::StrongReference, "kAAFTypeID_ContainerDefinitionStrongReference", 0x20, 0, ""},
		{0x05050300, TypeKind::Set, "kAAFTypeID_ContainerDefinitionStrongReferenceSet", 0x05020c00, 0, ""},
		{0x05021100, TypeKind::StrongReference, "kAAFTypeID_InterpolationDefinitionStrongReference", 0x21, 0, ""},
		{0x05050600, TypeKind::Set, "kAAFTypeID_InterpolationDefinitionStrongReferenceSet", 0x05021100, 0, ""},
		{0x04100200, TypeKind::Stream, "Stream", 0, 0, ""},
		{0x05021200, TypeKind::StrongReference, "kAAFTypeID_LocatorStrongReference", 0x31, 0, ""},
		{0x05060400, TypeKind::VariableArray, "kAAFTypeID_LocatorStrongReferenceVector", 0x05021200, 0, ""},
		{0x05010200, TypeKind::WeakReference, "ContainerDefinitionWeakReference", 0x20, 0, ""},
		{0x04100100, TypeKind::VariableArray, "aafDataValue", 0x01010100, 0, ""},
		{0x01010600, TypeKind::Integer, "aafInt16", 1, 2, ""},
		{0x03010500, TypeKind::Record, "DateStruct", 0, 0, "year=01010600 month=01010100 day=01010100"},
		{0x03010600, TypeKind::Record, "TimeStruct", 0, 0,
			"hour=01010100 minute=01010100 second=01010100 fraction=01010100"},
		{0x03010700, TypeKind::Record, "TimeStamp", 0, 0, "date=03010500 time=03010600"},
		{0x05020100, TypeKind::StrongReference, "kAAFTypeID_ContentStorageStrongReference", 0x18, 0, ""},
		{0x05020200, TypeKind::StrongReference, "kAAFTypeID_DictionaryStrongReference", 0x22, 0, ""},
		{0x01010500, TypeKind::Integer, "aafInt8", 1, 1, ""},
		{0x03010300, TypeKind::Record, "VersionType", 0, 0, "major=01010500 minor=01010500"},
		{0x05021000, TypeKind::StrongReference, "kAAFTypeID_IdentificationStrongReference", 0x30, 0, ""},
		{0x05060300, TypeKind::VariableArray, "kAAFTypeID_IdentificationStrongReferenceVector", 0x05021000, 0, ""},
		{0x05021400, TypeKind::StrongReference, "kAAFTypeID_MobSlotStrongReference", 0x38, 0, ""},
		{0x05060500, TypeKind::VariableArray, "kAAFTypeID_MobSlotStrongReferenceVector", 0x05021400, 0, ""},
		{0x02020104, TypeKind::ExtendibleEnumeration, "UsageType", 0, 0,
			"Usage_SubClip=0500 Usage_AdjustedClip=0600 Usage_TopLevel=0700 Usage_LowerLevel=0800 Usage_Template=0900"},
		{0x05020300, TypeKind::StrongReference, "kAAFTypeID_EssenceDescriptorStrongReference", 0x24, 0, ""},
		{0x05010500, TypeKind::WeakReference, "InterpolationDefinitionWeakReference", 0x21, 0, ""},
		{0x05020d00, TypeKind::StrongReference, "kAAFTypeID_ControlPointStrongReference", 0x19, 0, ""},
		{0x05060200, TypeKind::VariableArray, "kAAFTypeID_ControlPointStrongReferenceVector", 0x05020d00, 0, ""},
		{0x05021900, TypeKind::StrongReference, "kAAFTypeID_PropertyDefinitionStrongReference", 0x0202, 0, ""},
		{0x05050b00, TypeKind::Set, "kAAFTypeID_PropertyDefinitionStrongReferenceSet", 0x05021900, 0, ""},
		{0x04010600, TypeKind::VariableArray, "aafAUIDArray", 0x01030100, 0, ""},
		{0x04010500, TypeKind::VariableArray, "aafStringArray", 0x01100100, 0, ""},
		{0x04010400, TypeKind::VariableArray, "aafInt64Array", 0x01010800, 0, ""},
		{0x05040200, TypeKind::VariableArray, "kAAFTypeID_TypeDefinitionWeakReferenceVector", 0x05010900, 0, ""},
		{0x05020900, TypeKind::StrongReference, "kAAFTypeID_ClassDefinitionStrongReference", 0x0201, 0, ""},
		{0x05050100, TypeKind::Set, "kAAFTypeID_ClassDefinitionStrongReferenceSet", 0x05020900, 0, ""},
		{0x05021b00, TypeKind::StrongReference, "kAAFTypeID_TypeDefinitionStrongReference", 0x0203, 0, ""},
		{0x05050c00, TypeKind::Set, "kAAFTypeID_TypeDefinitionStrongReferenceSet", 0x05021b00, 0, ""},
	};
}
